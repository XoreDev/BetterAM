#pragma once

#include "betteram/core/dj_automix_dsp.hpp"
#include "betteram/core/track_analyzer.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace betteram::runtime {

struct TrackBAnalysisResult {
    bool valid{false};
    double raw_bpm{0.0};              // Canonical onset-autocorrelation BPM [65..180]
    double bpm{0.0};                  // Octave-resolved BPM (matched against Track A BPM when known)
    double bpm_conf{0.0};             // [0..1] tempo confidence
    betteram::core::DjKeyEstimate key{0, true, 0, '\0', 0.0f};
    double intro_silence_sec{0.0};    // Leading silence duration where frame RMS < -42 dBFS
    double first_beat_sec{0.0};       // Beat-grid-aligned first strong downbeat offset (>= intro_silence_sec)
    double intro_lufs{-70.0};         // ITU-R BS.1770-4 gated LUFS over first 4.0s after silence
    double avg_lufs{-70.0};           // Full-preview ITU-R BS.1770-4 gated LUFS
    double intro_vocal_presence{0.0}; // [0..1] vocal presence estimate in first 6.0s (300 Hz - 3.4 kHz)
};

namespace track_b_detail {

inline constexpr double kPi = std::numbers::pi_v<double>;
inline constexpr double kTwoPi = 2.0 * kPi;

// -42 dBFS linear RMS threshold: 10^(-42 / 20)
inline constexpr double kSilence42Rms = 0.007943282347242814;
// -36 dBFS linear RMS threshold: 10^(-36 / 20) (immediate onset override)
inline constexpr double kSilence36Rms = 0.015848931924611134;
// ITU-R BS.1770-4 absolute gate (-70 LUFS): 10^((-70.0 + 0.691) / 10.0)
inline constexpr double kLufsAbsGateEnergy = 1.1724653042874997e-7;

inline double sanitize_sample(float s) noexcept {
    return std::isfinite(s) ? static_cast<double>(s) : 0.0;
}

struct BiquadStereo {
    double b0{1.0}, b1{0.0}, b2{0.0}, a1{0.0}, a2{0.0};
    double z1_l{0.0}, z2_l{0.0};
    double z1_r{0.0}, z2_r{0.0};

    void set_highshelf(double freq_hz, double gain_db, double q, double fs) noexcept {
        const double f = std::clamp(freq_hz, 20.0, fs * 0.45);
        const double a = std::pow(10.0, gain_db / 40.0);
        const double w0 = kTwoPi * f / fs;
        const double cw0 = std::cos(w0);
        const double sw0 = std::sin(w0);
        const double alpha = sw0 / (2.0 * std::max(0.1, q));
        const double two_sqrt_a_alpha = 2.0 * std::sqrt(a) * alpha;

        const double a0 = (a + 1.0) - (a - 1.0) * cw0 + two_sqrt_a_alpha;
        b0 = (a * ((a + 1.0) + (a - 1.0) * cw0 + two_sqrt_a_alpha)) / a0;
        b1 = (-2.0 * a * ((a - 1.0) + (a + 1.0) * cw0)) / a0;
        b2 = (a * ((a + 1.0) + (a - 1.0) * cw0 - two_sqrt_a_alpha)) / a0;
        a1 = (2.0 * ((a - 1.0) - (a + 1.0) * cw0)) / a0;
        a2 = ((a + 1.0) - (a - 1.0) * cw0 - two_sqrt_a_alpha) / a0;
    }

    void set_highpass(double freq_hz, double q, double fs) noexcept {
        const double f = std::clamp(freq_hz, 10.0, fs * 0.45);
        const double w0 = kTwoPi * f / fs;
        const double cw0 = std::cos(w0);
        const double sw0 = std::sin(w0);
        const double alpha = sw0 / (2.0 * std::max(0.1, q));
        const double a0 = 1.0 + alpha;
        b0 = ((1.0 + cw0) * 0.5) / a0;
        b1 = -(1.0 + cw0) / a0;
        b2 = ((1.0 + cw0) * 0.5) / a0;
        a1 = (-2.0 * cw0) / a0;
        a2 = (1.0 - alpha) / a0;
    }

    void set_lowpass(double freq_hz, double q, double fs) noexcept {
        const double f = std::clamp(freq_hz, 20.0, fs * 0.45);
        const double w0 = kTwoPi * f / fs;
        const double cw0 = std::cos(w0);
        const double sw0 = std::sin(w0);
        const double alpha = sw0 / (2.0 * std::max(0.1, q));
        const double a0 = 1.0 + alpha;
        b0 = ((1.0 - cw0) * 0.5) / a0;
        b1 = (1.0 - cw0) / a0;
        b2 = ((1.0 - cw0) * 0.5) / a0;
        a1 = (-2.0 * cw0) / a0;
        a2 = (1.0 - alpha) / a0;
    }

    void process(double& l, double& r) noexcept {
        const double yl = b0 * l + z1_l;
        z1_l = b1 * l - a1 * yl + z2_l;
        z2_l = b2 * l - a2 * yl;
        l = yl;

        const double yr = b0 * r + z1_r;
        z1_r = b1 * r - a1 * yr + z2_r;
        z2_r = b2 * r - a2 * yr;
        r = yr;
    }
};

inline double compute_gated_lufs_window(
    const float* interleaved_lr,
    std::size_t start_frame,
    std::size_t end_frame,
    double sample_rate_hz) {
    if (!interleaved_lr || end_frame <= start_frame || sample_rate_hz < 8000.0) {
        return -70.0;
    }

    BiquadStereo k_shelf;
    k_shelf.set_highshelf(1681.974450955533, 3.999843853973347, 0.7071752369554196, sample_rate_hz);
    BiquadStereo k_hp;
    k_hp.set_highpass(38.13547087602444, 0.5003270373238773, sample_rate_hz);

    const std::size_t block_frames = std::max<std::size_t>(
        1u, static_cast<std::size_t>(std::lround(sample_rate_hz * 0.10)));
    std::vector<double> energies;
    energies.reserve((end_frame - start_frame) / block_frames + 2u);

    double sq_l = 0.0;
    double sq_r = 0.0;
    std::size_t accum = 0;

    for (std::size_t f = start_frame; f < end_frame; ++f) {
        double kl = sanitize_sample(interleaved_lr[2u * f]);
        double kr = sanitize_sample(interleaved_lr[2u * f + 1u]);
        k_shelf.process(kl, kr);
        k_hp.process(kl, kr);
        sq_l += kl * kl;
        sq_r += kr * kr;
        ++accum;
        if (accum >= block_frames) {
            const double inv_b = 1.0 / static_cast<double>(accum);
            energies.push_back((sq_l + sq_r) * inv_b);
            sq_l = 0.0;
            sq_r = 0.0;
            accum = 0;
        }
    }
    if (accum > 0) {
        const double inv_b = 1.0 / static_cast<double>(accum);
        energies.push_back((sq_l + sq_r) * inv_b);
    }

    double abs_sum = 0.0;
    std::size_t abs_count = 0;
    for (double e : energies) {
        if (e > kLufsAbsGateEnergy) {
            abs_sum += e;
            ++abs_count;
        }
    }
    if (abs_count == 0) {
        return -70.0;
    }

    const double rel_thresh = (abs_sum / static_cast<double>(abs_count)) * 0.1; // -10 LU
    double rel_sum = 0.0;
    std::size_t rel_count = 0;
    for (double e : energies) {
        if (e > kLufsAbsGateEnergy && e >= rel_thresh) {
            rel_sum += e;
            ++rel_count;
        }
    }
    const double mean_e = (rel_count > 0)
        ? (rel_sum / static_cast<double>(rel_count))
        : (abs_sum / static_cast<double>(abs_count));
    return std::clamp(-0.691 + 10.0 * std::log10(std::max(1e-12, mean_e)), -70.0, 0.0);
}

// Estimates vocal presence [0..1] in the first 6 seconds after silence using:
// 1. 300 Hz - 3.4 kHz formant band mid/side center energy ratio
// 2. 12-band log-spaced Goertzel spectral flatness (Wiener entropy -> harmonicity)
// 3. Syllabic envelope modulation across 16 ms frames
inline double estimate_intro_vocal_presence(
    const float* interleaved_lr,
    std::size_t start_frame,
    std::size_t total_frames,
    double sample_rate_hz) {
    if (!interleaved_lr || start_frame >= total_frames || sample_rate_hz < 8000.0) {
        return 0.0;
    }

    const std::size_t max_frames = static_cast<std::size_t>(std::llround(sample_rate_hz * 6.0));
    const std::size_t end_frame = std::min(total_frames, start_frame + max_frames);
    if (end_frame <= start_frame) {
        return 0.0;
    }

    // Decimate to ~8 kHz so Nyquist (~4 kHz) covers the 300 Hz - 3.4 kHz vocal formant band cleanly.
    const std::size_t decim = std::max<std::size_t>(
        1u, static_cast<std::size_t>(std::lround(sample_rate_hz / 8000.0)));
    const double fs_v = sample_rate_hz / static_cast<double>(decim);
    if (fs_v < 7000.0) {
        return 0.0;
    }

    // Bandpass filters for 300 Hz - 3.4 kHz on decimated Mid and Side channels (l=mid, r=side)
    BiquadStereo vocal_hp;
    vocal_hp.set_highpass(300.0, 0.7071067811865476, fs_v);
    BiquadStereo vocal_lp;
    vocal_lp.set_lowpass(3400.0, 0.7071067811865476, fs_v);

    const std::size_t decimated_cap = (end_frame - start_frame) / decim + 2u;
    std::vector<double> mid_full;
    std::vector<double> mid_vocal;
    std::vector<double> side_vocal;
    mid_full.reserve(decimated_cap);
    mid_vocal.reserve(decimated_cap);
    side_vocal.reserve(decimated_cap);

    double acc_m = 0.0;
    double acc_s = 0.0;
    std::size_t acc_n = 0;
    for (std::size_t f = start_frame; f < end_frame; ++f) {
        const double l = sanitize_sample(interleaved_lr[2u * f]);
        const double r = sanitize_sample(interleaved_lr[2u * f + 1u]);
        acc_m += 0.5 * (l + r);
        acc_s += 0.5 * (l - r);
        ++acc_n;
        if (acc_n >= decim) {
            const double inv_d = 1.0 / static_cast<double>(acc_n);
            const double m = acc_m * inv_d;
            const double s = acc_s * inv_d;
            double mv = m;
            double sv = s;
            vocal_hp.process(mv, sv);
            vocal_lp.process(mv, sv);
            mid_full.push_back(m);
            mid_vocal.push_back(mv);
            side_vocal.push_back(sv);
            acc_m = 0.0;
            acc_s = 0.0;
            acc_n = 0;
        }
    }

    constexpr std::size_t kWin = 256u; // ~32 ms @ 8 kHz
    constexpr std::size_t kHop = 128u; // ~16 ms hop
    if (mid_full.size() < kWin) {
        return 0.0;
    }

    std::array<double, kWin> hann{};
    for (std::size_t i = 0; i < kWin; ++i) {
        hann[i] = 0.5 * (1.0 - std::cos(kTwoPi * static_cast<double>(i) / static_cast<double>(kWin)));
    }

    // 12 log-spaced formant probe frequencies across 300 Hz .. 3.4 kHz
    static constexpr std::array<double, 12> kVocalBandHz = {
        320.0, 400.0, 500.0, 630.0, 800.0, 1000.0,
        1250.0, 1600.0, 2000.0, 2500.0, 3000.0, 3350.0
    };
    std::array<double, 12> goertzel_coeff{};
    std::size_t active_bins = 0;
    for (std::size_t b = 0; b < kVocalBandHz.size(); ++b) {
        if (kVocalBandHz[b] < fs_v * 0.46) {
            goertzel_coeff[b] = 2.0 * std::cos(kTwoPi * kVocalBandHz[b] / fs_v);
            ++active_bins;
        } else {
            goertzel_coeff[b] = 0.0;
        }
    }
    if (active_bins < 6u) {
        return 0.0;
    }

    std::vector<double> frame_scores;
    std::vector<double> frame_vocal_rms;
    frame_scores.reserve((mid_full.size() - kWin) / kHop + 1u);
    frame_vocal_rms.reserve(frame_scores.capacity());

    for (std::size_t pos = 0; pos + kWin <= mid_full.size(); pos += kHop) {
        double e_full = 0.0;
        double e_mv = 0.0;
        double e_sv = 0.0;
        for (std::size_t i = 0; i < kWin; ++i) {
            const double mf = mid_full[pos + i];
            const double mv = mid_vocal[pos + i];
            const double sv = side_vocal[pos + i];
            e_full += mf * mf;
            e_mv += mv * mv;
            e_sv += sv * sv;
        }
        const double inv_w = 1.0 / static_cast<double>(kWin);
        const double rms_full = std::sqrt(e_full * inv_w);
        if (rms_full < 0.0055) { // Skip silent/quiet frames (< -45 dBFS)
            continue;
        }

        const double vocal_rms = std::sqrt(e_mv * inv_w);
        frame_vocal_rms.push_back(vocal_rms);

        const double center_ratio = e_mv / std::max(1e-12, e_mv + e_sv);
        const double band_ratio = e_mv / std::max(1e-12, e_full);

        // Spectral flatness (Wiener entropy) across the 300 Hz - 3.4 kHz formant sub-bands
        double log_sum = 0.0;
        double lin_sum = 0.0;
        for (std::size_t b = 0; b < active_bins; ++b) {
            const double coeff = goertzel_coeff[b];
            double s0 = 0.0;
            double s1 = 0.0;
            double s2 = 0.0;
            for (std::size_t i = 0; i < kWin; ++i) {
                s0 = (mid_vocal[pos + i] * hann[i]) + coeff * s1 - s2;
                s2 = s1;
                s1 = s0;
            }
            const double pwr = std::max(1e-12, s1 * s1 + s2 * s2 - coeff * s1 * s2);
            log_sum += std::log(pwr);
            lin_sum += pwr;
        }
        const double inv_bins = 1.0 / static_cast<double>(active_bins);
        const double geo_mean = std::exp(log_sum * inv_bins);
        const double arith_mean = std::max(1e-12, lin_sum * inv_bins);
        const double sfm = std::clamp(geo_mean / arith_mean, 0.0, 1.0);

        // Harmonic/formant-rich vocals have low spectral flatness; noise/hats approach 1.0
        const double harmonicity = std::clamp((0.86 - sfm) / 0.72, 0.0, 1.0);
        const double center_score = std::clamp((center_ratio - 0.36) / 0.54, 0.0, 1.0);
        const double band_score = std::clamp((band_ratio - 0.06) / 0.42, 0.0, 1.0);

        frame_scores.push_back(harmonicity * center_score * band_score);
    }

    if (frame_scores.empty()) {
        return 0.0;
    }

    // Syllabic envelope modulation (singing modulates energy; static pads/drones are flat)
    double env_mean = 0.0;
    for (double v : frame_vocal_rms) env_mean += v;
    env_mean /= static_cast<double>(frame_vocal_rms.size());
    double env_var = 0.0;
    for (double v : frame_vocal_rms) {
        const double d = v - env_mean;
        env_var += d * d;
    }
    const double env_cv = std::sqrt(env_var / static_cast<double>(frame_vocal_rms.size())) /
                          std::max(1e-9, env_mean);
    const double mod_factor = std::clamp(0.72 + 0.28 * std::clamp((env_cv - 0.12) / 0.55, 0.0, 1.0), 0.72, 1.0);

    // Focus on the upper half of active frames so brief vocal pauses between phrases don't erase vocal detection
    std::sort(frame_scores.begin(), frame_scores.end(), std::greater<double>());
    const std::size_t top_n = std::max<std::size_t>(1u, (frame_scores.size() + 1u) / 2u);
    double top_sum = 0.0;
    for (std::size_t i = 0; i < top_n; ++i) {
        top_sum += frame_scores[i];
    }
    const double raw_score = (top_sum / static_cast<double>(top_n)) * mod_factor;
    return std::clamp(raw_score, 0.0, 1.0);
}

} // namespace track_b_detail

// Normalizes an album title (trim, collapse internal whitespace, ASCII lowercase) for same-album comparison.
[[nodiscard]] inline std::string normalize_album_name(std::string_view input) {
    std::size_t begin = 0;
    std::size_t end = input.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(input[begin])) != 0) {
        ++begin;
    }
    while (end > begin && std::isspace(static_cast<unsigned char>(input[end - 1u])) != 0) {
        --end;
    }
    std::string out;
    out.reserve(end - begin);
    bool prev_space = false;
    for (std::size_t i = begin; i < end; ++i) {
        const unsigned char ch = static_cast<unsigned char>(input[i]);
        if (std::isspace(ch) != 0) {
            if (!prev_space) {
                out.push_back(' ');
                prev_space = true;
            }
        } else {
            out.push_back(static_cast<char>(std::tolower(ch)));
            prev_space = false;
        }
    }
    return out;
}

// Returns true when both album strings are non-empty and match case-insensitively after normalization.
[[nodiscard]] inline bool is_same_album_continuity(std::string_view album_a, std::string_view album_b) {
    const std::string na = normalize_album_name(album_a);
    if (na.empty()) return false;
    const std::string nb = normalize_album_name(album_b);
    return !nb.empty() && na == nb;
}

// Resolves half-time / double-time BPM octave ambiguity for Track B against Track A's live BPM.
// Keeps canonical BPM untouched if Track A's BPM is unknown or already in the same octave.
[[nodiscard]] inline double resolve_bpm_octave(double track_b_bpm, double ref_track_a_bpm) noexcept {
    if (!std::isfinite(track_b_bpm) || track_b_bpm < 40.0 || track_b_bpm > 240.0) {
        return track_b_bpm;
    }
    if (!std::isfinite(ref_track_a_bpm) || ref_track_a_bpm < 45.0 || ref_track_a_bpm > 220.0) {
        return track_b_bpm;
    }

    const double base_dist = std::abs(std::log2(track_b_bpm / ref_track_a_bpm));
    double best_bpm = track_b_bpm;
    double best_dist = base_dist;

    const std::array<double, 2> oct_cands = {track_b_bpm * 0.5, track_b_bpm * 2.0};
    for (double cand : oct_cands) {
        if (cand < 60.0 || cand > 200.0) continue;
        const double dist = std::abs(std::log2(cand / ref_track_a_bpm));
        // Only fold octave if it brings Track B substantially closer to Track A (e.g. 68 <-> 136 BPM).
        if (dist < best_dist * 0.55 && dist < 0.32) {
            best_dist = dist;
            best_bpm = cand;
        }
    }
    return best_bpm;
}

// Computes loudness jump delta (Track B intro LUFS minus Track A outro LUFS), clamped to [-24, +24] dB.
[[nodiscard]] inline float compute_loudness_jump_db(
    double track_b_intro_lufs,
    double track_a_outro_lufs) noexcept {
    if (!std::isfinite(track_b_intro_lufs) || !std::isfinite(track_a_outro_lufs) ||
        track_b_intro_lufs <= -60.0 || track_a_outro_lufs <= -60.0) {
        return 0.0f;
    }
    return static_cast<float>(std::clamp(track_b_intro_lufs - track_a_outro_lufs, -24.0, 24.0));
}

// Computes beat-quantized Mix Now lead-in delay in [0.25s..0.95s] snapped to Track A's next beat boundary.
[[nodiscard]] inline float compute_beat_quantized_mix_now_lead_sec(
    double cur_pos_sec,
    double bpm,
    double bpm_conf,
    double first_beat_sec,
    bool beat_quantized_enabled) noexcept {
    constexpr float kDefaultLeadSec = 0.35f;
    if (!beat_quantized_enabled ||
        !std::isfinite(bpm) || bpm < 45.0 || bpm > 220.0 ||
        !std::isfinite(bpm_conf) || bpm_conf < 0.22) {
        return kDefaultLeadSec;
    }

    const double beat_period = 60.0 / bpm;
    const double anchor = (std::isfinite(first_beat_sec) && first_beat_sec >= 0.0 && first_beat_sec < 30.0)
        ? first_beat_sec
        : 0.0;
    const double pos = (std::isfinite(cur_pos_sec) && cur_pos_sec >= 0.0) ? cur_pos_sec : 0.0;
    const double elapsed = std::max(0.0, pos - anchor);
    const double phase = std::fmod(elapsed, beat_period);

    double lead = beat_period - phase;
    while (lead < 0.25) {
        lead += beat_period;
    }
    if (lead > 0.95) {
        // For slow tempos where the next full beat exceeds 0.95s, snap to the intervening half-beat if in range.
        const double half_beat = lead - 0.5 * beat_period;
        if (half_beat >= 0.25 && half_beat <= 0.95) {
            lead = half_beat;
        }
    }
    return static_cast<float>(std::clamp(lead, 0.25, 0.95));
}

// Formats a concise live mixing badge for the UI (e.g. "Echo Throw • 124 BPM • 8A → 8A").
[[nodiscard]] inline std::string format_live_mix_badge(
    std::string_view archetype_short_label,
    double target_bpm,
    std::string_view key_a,
    std::string_view key_b,
    bool same_album_gapless = false) {
    if (same_album_gapless) {
        return "Gapless Album Continuity";
    }
    std::ostringstream oss;
    oss << (archetype_short_label.empty() ? std::string_view("BetterAM AutoMix") : archetype_short_label);
    if (std::isfinite(target_bpm) && target_bpm >= 40.0 && target_bpm <= 240.0) {
        oss << " \xE2\x80\xA2 " << static_cast<int>(std::lround(target_bpm)) << " BPM";
    }
    if (!key_a.empty() && !key_b.empty()) {
        oss << " \xE2\x80\xA2 " << key_a << " \xE2\x86\x92 " << key_b;
    } else if (!key_b.empty()) {
        oss << " \xE2\x80\xA2 " << key_b;
    }
    return oss.str();
}

// Comprehensive Track B pre-transition intro analyzer for decoded stereo float32 PCM.
// Computes canonical + octave-resolved BPM, beat-grid-aligned first downbeat, -42 dBFS intro
// silence trim, first-4s intro LUFS, full-preview avg LUFS, first-6s vocal presence, and Camelot key.
[[nodiscard]] inline TrackBAnalysisResult analyze_track_b_intro(
    const float* interleaved_lr,
    std::size_t frames,
    double sample_rate_hz,
    double ref_track_a_bpm = 0.0) {
    TrackBAnalysisResult out{};
    if (!interleaved_lr || frames == 0 || !std::isfinite(sample_rate_hz) ||
        sample_rate_hz < 8000.0 || sample_rate_hz > 384000.0) {
        return out;
    }

    const auto base = betteram::core::analyze_intro_pcm(interleaved_lr, frames, sample_rate_hz);
    if (!base.valid) {
        return out;
    }

    out.valid = true;
    out.raw_bpm = base.bpm;
    out.bpm = resolve_bpm_octave(base.bpm, ref_track_a_bpm);
    out.bpm_conf = base.bpm_conf;
    out.key = base.key;
    out.avg_lufs = base.avg_lufs;

    // 1. 5 ms hop RMS + kick-weighted onset flux for -42 dBFS silence trim & beat-grid phase lock
    const std::size_t hop_frames = std::max<std::size_t>(
        1u, static_cast<std::size_t>(std::lround(sample_rate_hz * 0.005)));
    const double hop_sec = static_cast<double>(hop_frames) / sample_rate_hz;
    const std::size_t num_hops = (frames + hop_frames - 1u) / hop_frames;

    std::vector<double> full_rms(num_hops, 0.0);
    std::vector<double> onset_flux(num_hops, 0.0);

    track_b_detail::BiquadStereo bass_lp;
    bass_lp.set_lowpass(120.0, 0.7071067811865476, sample_rate_hz);
    double prev_bass_rms = 0.0;
    double prev_full_rms = 0.0;

    for (std::size_t h = 0; h < num_hops; ++h) {
        const std::size_t f_begin = h * hop_frames;
        const std::size_t f_end = std::min(frames, f_begin + hop_frames);
        const std::size_t count = f_end - f_begin;

        double full_sq = 0.0;
        double bass_sq = 0.0;
        for (std::size_t f = f_begin; f < f_end; ++f) {
            const double l = track_b_detail::sanitize_sample(interleaved_lr[2u * f]);
            const double r = track_b_detail::sanitize_sample(interleaved_lr[2u * f + 1u]);
            const double mid = 0.5 * (l + r);
            full_sq += l * l + r * r;
            double bl = mid;
            double br = 0.0;
            bass_lp.process(bl, br);
            bass_sq += bl * bl;
        }
        const double inv_n = 1.0 / static_cast<double>(std::max<std::size_t>(1u, count));
        const double f_rms = std::sqrt(full_sq * (0.5 * inv_n));
        const double b_rms = std::sqrt(bass_sq * inv_n);
        full_rms[h] = f_rms;
        onset_flux[h] = std::max(0.0, b_rms - prev_bass_rms) * 1.85 +
                        std::max(0.0, f_rms - prev_full_rms) * 0.45;
        prev_bass_rms = b_rms;
        prev_full_rms = f_rms;
    }

    // -42 dBFS intro silence end (require 2 consecutive 5 ms hops >= -42 dBFS or single hop >= -36 dBFS)
    std::size_t first_nonsilent_hop = num_hops;
    for (std::size_t h = 0; h < num_hops; ++h) {
        const bool strong_single = (full_rms[h] >= track_b_detail::kSilence36Rms);
        const bool sustained_42 = (full_rms[h] >= track_b_detail::kSilence42Rms) &&
                                  (h + 1u < num_hops && full_rms[h + 1u] >= track_b_detail::kSilence42Rms);
        if (strong_single || sustained_42) {
            first_nonsilent_hop = h;
            break;
        }
    }

    if (first_nonsilent_hop >= num_hops) {
        // Ultra-quiet acoustic track below -42 dBFS: fall back gracefully to -48 dBFS baseline.
        out.intro_silence_sec = base.intro_silence_sec;
        first_nonsilent_hop = std::min(
            num_hops > 0 ? num_hops - 1u : 0u,
            static_cast<std::size_t>(std::llround(out.intro_silence_sec / hop_sec)));
    } else {
        out.intro_silence_sec = static_cast<double>(first_nonsilent_hop) * hop_sec;
    }

    // 2. Beat-grid-aligned first strong downbeat offset (>= intro_silence_sec)
    out.first_beat_sec = std::max(out.intro_silence_sec, base.first_beat_sec);
    if (out.raw_bpm >= 50.0 && out.raw_bpm <= 200.0 && out.bpm_conf >= 0.18 &&
        first_nonsilent_hop + 16u < num_hops) {
        const double beat_hops = (60.0 / out.raw_bpm) / hop_sec;
        const std::size_t search_span = std::min<std::size_t>(
            num_hops - first_nonsilent_hop,
            std::max<std::size_t>(1u, static_cast<std::size_t>(std::ceil(beat_hops))));

        double best_grid_score = -1.0;
        std::size_t best_phase_hop = first_nonsilent_hop;
        for (std::size_t offset = 0; offset < search_span; ++offset) {
            const double start_h = static_cast<double>(first_nonsilent_hop + offset);
            double score = 0.0;
            for (int beat_idx = 0; beat_idx < 16; ++beat_idx) {
                const std::size_t center = static_cast<std::size_t>(
                    std::llround(start_h + static_cast<double>(beat_idx) * beat_hops));
                if (center >= num_hops) break;
                double local_peak = onset_flux[center];
                if (center > first_nonsilent_hop) {
                    local_peak = std::max(local_peak, onset_flux[center - 1u] * 0.85);
                }
                if (center + 1u < num_hops) {
                    local_peak = std::max(local_peak, onset_flux[center + 1u] * 0.85);
                }
                // Weight earlier beats slightly higher so we lock onto the true intro downbeat
                const double w = (beat_idx == 0) ? 1.20 : 1.0;
                score += local_peak * w;
            }
            if (score > best_grid_score) {
                best_grid_score = score;
                best_phase_hop = first_nonsilent_hop + offset;
            }
        }

        if (best_grid_score > 0.01) {
            // Refine within +/-3 hops (+/-15 ms) to exact local onset peak
            const std::size_t lo = (best_phase_hop > first_nonsilent_hop + 3u)
                ? (best_phase_hop - 3u)
                : first_nonsilent_hop;
            const std::size_t hi = std::min(num_hops - 1u, best_phase_hop + 3u);
            std::size_t peak_hop = best_phase_hop;
            for (std::size_t h = lo; h <= hi; ++h) {
                if (onset_flux[h] > onset_flux[peak_hop]) {
                    peak_hop = h;
                }
            }
            out.first_beat_sec = std::max(out.intro_silence_sec, static_cast<double>(peak_hop) * hop_sec);
        }
    }

    // 3. First-4s Intro LUFS (ITU-R BS.1770-4 gated loudness starting after intro silence)
    const std::size_t nonsilent_frame = std::min(frames, first_nonsilent_hop * hop_frames);
    const std::size_t intro_4s_end = std::min(
        frames, nonsilent_frame + static_cast<std::size_t>(std::llround(sample_rate_hz * 4.0)));
    const double intro_lufs = track_b_detail::compute_gated_lufs_window(
        interleaved_lr, nonsilent_frame, intro_4s_end, sample_rate_hz);
    out.intro_lufs = (intro_lufs > -68.0) ? intro_lufs : out.avg_lufs;

    // 4. First-6s Vocal Presence estimate (300 Hz - 3.4 kHz spectral flatness + center ratio + modulation)
    out.intro_vocal_presence = track_b_detail::estimate_intro_vocal_presence(
        interleaved_lr, nonsilent_frame, frames, sample_rate_hz);

    return out;
}

// ============================================================================
// Smart Long-Outro Detector (battles 25s-60s+ fading, silent, or dragging outros)
// ============================================================================
// Pure deterministic hysteresis detector fed every poll tick (~40-60 ms).
// Strictly gated to the final 38% of tracks >= 65s so mid-song quiet bridges never false-trigger!
enum class SmartOutroReason : std::uint8_t {
    None = 0u,
    CachedOutroPoint = 1u,      // Song's previously detected long-outro drop point from SQLite
    DeadSilentTail = 2u,        // Near-silence (<= -38 LUFS or rms < 0.006) held >= 1.5s
    QuietFadingOutro = 3u,      // >= 7.5 dB below song body or rms < 48% body + low vocals held >= 3.2s
    LongInstrumentalOutro = 4u  // Long track (>= 140s), last 30%/50s, no vocals (< 0.16) + lower energy held >= 5.5s
};

struct SmartOutroSample {
    double cur_sec{0.0};
    double dur_sec{0.0};
    double planned_blend_sec{8.0};
    double momentary_lufs{-70.0};
    double short_rms{0.0};
    double rolling_rms{0.0};
    double vocal_activity{0.0};
    double cached_outro_drop_sec{0.0};
    double dt_sec{0.05};
    bool enabled{true};
    bool gapless_protected{false};
    bool has_up_next{true};
};

struct SmartOutroDecision {
    bool trigger{false};
    SmartOutroReason reason{SmartOutroReason::None};
    bool force_soft_bloom{false};
    double detected_outro_sec{0.0};
};

struct SmartOutroDetector {
    double body_lufs{-70.0};
    double body_rms{0.0};
    std::uint32_t body_samples{0u};

    double silence_hold_sec{0.0};
    double fade_hold_sec{0.0};
    double instr_hold_sec{0.0};
    bool triggered_this_track{false};

    void reset() noexcept {
        body_lufs = -70.0;
        body_rms = 0.0;
        body_samples = 0u;
        silence_hold_sec = 0.0;
        fade_hold_sec = 0.0;
        instr_hold_sec = 0.0;
        triggered_this_track = false;
    }

    [[nodiscard]] SmartOutroDecision update(const SmartOutroSample& in) noexcept {
        SmartOutroDecision out{};
        if (triggered_this_track || !in.enabled || in.gapless_protected || !in.has_up_next) {
            silence_hold_sec = 0.0;
            fade_hold_sec = 0.0;
            instr_hold_sec = 0.0;
            return out;
        }
        if (!std::isfinite(in.cur_sec) || !std::isfinite(in.dur_sec) || in.dur_sec < 65.0) {
            return out;
        }
        const double dt = std::clamp(in.dt_sec, 0.0, 0.50);

        // Learn the track's true body loudness & RMS between 12s and 62% of duration (verses/choruses)
        if (in.cur_sec >= 12.0 && in.cur_sec <= in.dur_sec * 0.62) {
            if (std::isfinite(in.momentary_lufs) && in.momentary_lufs > -50.0 && in.momentary_lufs < 0.0) {
                if (body_samples == 0u || body_lufs <= -60.0) {
                    body_lufs = in.momentary_lufs;
                } else {
                    // Track upper-body reference with gentle smoothing so choruses anchor the reference
                    const double alpha = (in.momentary_lufs > body_lufs) ? 0.04 : 0.012;
                    body_lufs = body_lufs * (1.0 - alpha) + in.momentary_lufs * alpha;
                }
            }
            const double cur_rms = std::max(in.short_rms, in.rolling_rms);
            if (std::isfinite(cur_rms) && cur_rms > 0.015) {
                if (body_samples == 0u || body_rms <= 0.0) {
                    body_rms = cur_rms;
                } else {
                    const double alpha = (cur_rms > body_rms) ? 0.04 : 0.012;
                    body_rms = body_rms * (1.0 - alpha) + cur_rms * alpha;
                }
            }
            ++body_samples;
            silence_hold_sec = 0.0;
            fade_hold_sec = 0.0;
            instr_hold_sec = 0.0;
            return out;
        }

        const double rem_sec = in.dur_sec - in.cur_sec;
        const double blend = std::clamp(in.planned_blend_sec, 4.0, 22.0);
        // Only operate inside the long-outro zone: past max(50s, 62% of song), with > blend+2.5s left
        // (if <= blend+2.5s left, normal JIT end-of-song arming handles it!), and <= 75s remaining.
        const bool in_outro_zone =
            (in.cur_sec >= std::max(50.0, in.dur_sec * 0.62)) &&
            (rem_sec > blend + 2.5) &&
            (rem_sec <= 75.0);
        if (!in_outro_zone) {
            silence_hold_sec = 0.0;
            fade_hold_sec = 0.0;
            instr_hold_sec = 0.0;
            return out;
        }

        // Tier 0: Remembered long-outro drop point from previous play (SQLite track_analysis)
        if (std::isfinite(in.cached_outro_drop_sec) &&
            in.cached_outro_drop_sec >= std::max(50.0, in.dur_sec * 0.62) &&
            (in.dur_sec - in.cached_outro_drop_sec) > (blend + 3.5) &&
            (in.dur_sec - in.cached_outro_drop_sec) <= 75.0 &&
            in.cur_sec >= in.cached_outro_drop_sec) {
            triggered_this_track = true;
            out.trigger = true;
            out.reason = SmartOutroReason::CachedOutroPoint;
            out.force_soft_bloom = false;
            out.detected_outro_sec = in.cached_outro_drop_sec;
            return out;
        }

        const double ref_lufs = (body_lufs > -50.0) ? body_lufs : -14.0;
        const double ref_rms = (body_rms > 0.02)
            ? body_rms
            : std::max(0.05, in.rolling_rms);

        // Tier 1: Dead / near-silent tail (<= -38 LUFS or rms < 0.006) held continuously >= 1.5s
        const bool near_silent =
            (std::isfinite(in.momentary_lufs) && in.momentary_lufs <= -38.0) ||
            (std::isfinite(in.short_rms) && in.short_rms < 0.006);
        if (near_silent) {
            silence_hold_sec += dt;
            if (silence_hold_sec >= 1.5) {
                triggered_this_track = true;
                out.trigger = true;
                out.reason = SmartOutroReason::DeadSilentTail;
                out.force_soft_bloom = true;
                out.detected_outro_sec = std::max(in.dur_sec * 0.62, in.cur_sec - 1.0);
                return out;
            }
        } else {
            silence_hold_sec = 0.0;
        }

        // Tier 2: Long fading / quiet non-vocal outro held continuously >= 3.2s
        const bool quiet_vs_body =
            (std::isfinite(in.momentary_lufs) && in.momentary_lufs <= (ref_lufs - 7.5)) ||
            (ref_rms > 0.03 && std::isfinite(in.short_rms) && in.short_rms < ref_rms * 0.48);
        const bool low_vocals = !std::isfinite(in.vocal_activity) || (in.vocal_activity < 0.25);
        if (quiet_vs_body && low_vocals) {
            fade_hold_sec += dt;
            if (fade_hold_sec >= 3.2) {
                triggered_this_track = true;
                out.trigger = true;
                out.reason = SmartOutroReason::QuietFadingOutro;
                out.force_soft_bloom = (in.momentary_lufs <= ref_lufs - 11.0);
                out.detected_outro_sec = std::max(in.dur_sec * 0.62, in.cur_sec - 2.0);
                return out;
            }
        } else {
            fade_hold_sec = 0.0;
        }

        // Tier 3: Extended repetitive instrumental outro (long songs >= 140s, past 70%, <= 50s left,
        // vocals absent < 0.16 and energy visibly below body < 0.72x for 5.5 continuous seconds)
        const bool in_instr_zone =
            (in.dur_sec >= 140.0) &&
            (in.cur_sec >= in.dur_sec * 0.70) &&
            (rem_sec > blend + 4.0) &&
            (rem_sec <= 50.0);
        const bool instr_outro_now =
            in_instr_zone &&
            (!std::isfinite(in.vocal_activity) || in.vocal_activity < 0.16) &&
            ((ref_rms > 0.03 && std::isfinite(in.short_rms) && in.short_rms < ref_rms * 0.72) ||
             (std::isfinite(in.momentary_lufs) && in.momentary_lufs <= ref_lufs - 3.5));
        if (instr_outro_now) {
            instr_hold_sec += dt;
            if (instr_hold_sec >= 5.5) {
                triggered_this_track = true;
                out.trigger = true;
                out.reason = SmartOutroReason::LongInstrumentalOutro;
                out.force_soft_bloom = false;
                out.detected_outro_sec = std::max(in.dur_sec * 0.70, in.cur_sec - 3.0);
                return out;
            }
        } else {
            instr_hold_sec = 0.0;
        }

        return out;
    }
};

// ============================================================================
// Apple Sound Check (iTunNORM) Loudness Parser & Atmos <-> Stereo Trim Math
// ============================================================================
// Official Apple iTunNORM format: up to 10 space-separated 8-digit hex integers.
// Fields 0 & 1 (sc1000_L, sc1000_R) encode power relative to 1000 at Apple's -16.0 LUFS target:
//   track_lufs = -16.0 + 10 * log10(max(sc1000_L, sc1000_R) / 1000.0)
// Returns -70.0 when invalid/unparseable.
[[nodiscard]] inline double parse_itunnorm_soundcheck_lufs(std::string_view hex_str) noexcept {
    std::uint64_t vals[4]{};
    std::size_t count = 0u;
    std::size_t i = 0u;
    const std::size_t n = hex_str.size();
    while (i < n && count < 4u) {
        while (i < n && (hex_str[i] == ' ' || hex_str[i] == '\t' || hex_str[i] == '\r' || hex_str[i] == '\n')) {
            ++i;
        }
        if (i >= n) break;
        std::uint64_t v = 0u;
        std::size_t digits = 0u;
        while (i < n && digits < 12u) {
            const char c = hex_str[i];
            std::uint64_t d = 0u;
            if (c >= '0' && c <= '9') d = static_cast<std::uint64_t>(c - '0');
            else if (c >= 'a' && c <= 'f') d = static_cast<std::uint64_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') d = static_cast<std::uint64_t>(c - 'A' + 10);
            else break;
            v = (v << 4u) | d;
            ++digits;
            ++i;
        }
        if (digits == 0u) {
            while (i < n && hex_str[i] != ' ' && hex_str[i] != '\t') ++i;
            continue;
        }
        vals[count++] = v;
    }
    if (count < 2u) return -70.0;
    const std::uint64_t sc1000 = std::max(vals[0], vals[1]);
    if (sc1000 >= 10u && sc1000 <= 1000000u) {
        const double lufs = -16.0 + 10.0 * std::log10(static_cast<double>(sc1000) / 1000.0);
        return std::clamp(lufs, -40.0, -2.0);
    }
    if (count >= 4u) {
        const std::uint64_t sc2500 = std::max(vals[2], vals[3]);
        if (sc2500 >= 25u && sc2500 <= 2500000u) {
            const double lufs = -16.0 + 10.0 * std::log10(static_cast<double>(sc2500) / 2500.0);
            return std::clamp(lufs, -40.0, -2.0);
        }
    }
    return -70.0;
}

// Computes smooth Atmos <-> Stereo gain trim (in dB, applied to IncomingB ramping trim -> 0 dB)
// so crossing between -18 LUFS Dolby Atmos and -10 LUFS Stereo never causes a jarring volume jump!
[[nodiscard]] inline float compute_atmos_transition_trim_db(
    bool track_a_is_atmos,
    bool track_b_is_atmos,
    double track_a_lufs,
    double track_b_lufs) noexcept {
    const bool have_a = std::isfinite(track_a_lufs) && track_a_lufs > -55.0 && track_a_lufs < -1.0;
    const bool have_b = std::isfinite(track_b_lufs) && track_b_lufs > -55.0 && track_b_lufs < -1.0;

    // Fallback to Dolby Atmos (-18 LUFS) vs Apple Stereo (-12 LUFS) reference when SoundCheck is missing
    const double eff_a = have_a ? track_a_lufs : (track_a_is_atmos ? -18.0 : -12.0);
    const double eff_b = have_b ? track_b_lufs : (track_b_is_atmos ? -18.0 : -12.0);

    // Only apply automatic cross-format trim when crossing Atmos <-> Stereo OR when SoundCheck delta >= 4.5 dB
    const double delta_db = eff_b - eff_a; // positive = Track B is louder than Track A -> attenuate B entry
    if (track_a_is_atmos != track_b_is_atmos) {
        return static_cast<float>(std::clamp(-delta_db * 0.72, -9.0, 6.0));
    }
    if (have_a && have_b && std::abs(delta_db) >= 4.5) {
        return static_cast<float>(std::clamp(-delta_db * 0.55, -7.5, 4.5));
    }
    return 0.0f;
}

} // namespace betteram::runtime
