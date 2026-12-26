#include "betteram/core/track_analyzer.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <vector>

namespace betteram::core {

namespace {

constexpr double kPi = std::numbers::pi_v<double>;
constexpr double kTwoPi = 2.0 * kPi;

// -48 dBFS linear amplitude threshold: 10^(-48 / 20)
constexpr double kSilenceRmsThreshold = 0.003981071705534973;

// ITU-R BS.1770-4 absolute gate (-70 LUFS): 10^((-70.0 + 0.691) / 10.0)
constexpr double kLufsAbsGateEnergy = 1.1724653042874997e-7;

// Krumhansl-Schmuckler perceptual key profiles (rotated across 12 pitch classes C..B).
constexpr std::array<double, 12> kMajorProfile = {
    6.35, 2.23, 3.48, 2.33, 4.38, 4.09, 2.52, 5.19, 2.39, 3.66, 2.29, 2.88
};
constexpr std::array<double, 12> kMinorProfile = {
    6.33, 2.68, 3.52, 5.38, 2.60, 3.53, 2.54, 4.75, 3.98, 2.69, 3.34, 3.17
};

// Pitch class (0=C..11=B) -> Camelot wheel number (Major = B, Minor = A).
constexpr std::array<int, 12> kMajorToCamelot = {8, 3, 10, 5, 12, 7, 2, 9, 4, 11, 6, 1};
constexpr std::array<int, 12> kMinorToCamelot = {5, 12, 7, 2, 9, 4, 11, 6, 1, 8, 3, 10};

struct StereoBiquad {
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

double sanitize(float s) noexcept {
    return std::isfinite(s) ? static_cast<double>(s) : 0.0;
}

DjKeyEstimate estimate_key_chromagram(
    const float* interleaved_lr,
    std::size_t start_frame,
    std::size_t total_frames,
    double sample_rate_hz) {
    DjKeyEstimate out{0, true, 0, '\0', 0.0f};

    if (start_frame >= total_frames) return out;

    constexpr std::size_t kBlockSize = 512u;
    const std::size_t decim = std::max<std::size_t>(
        1u, static_cast<std::size_t>(std::lround(sample_rate_hz / 4000.0)));
    const double fs_c = sample_rate_hz / static_cast<double>(decim);

    std::array<double, kBlockSize> hann{};
    for (std::size_t i = 0; i < kBlockSize; ++i) {
        hann[i] = 0.5 * (1.0 - std::cos(kTwoPi * static_cast<double>(i) / static_cast<double>(kBlockSize)));
    }

    std::array<double, kBlockSize> block{};
    std::size_t block_pos = 0;
    std::size_t decim_cnt = 0;
    double decim_accum = 0.0;

    std::array<double, 12> chroma_sum{};
    int blocks_used = 0;

    auto process_block = [&]() {
        double energy = 0.0;
        for (double s : block) energy += s * s;
        if (energy < 1e-4) return;

        for (int pc = 0; pc < 12; ++pc) {
            double p_sum = 0.0;
            // Fold 4 musical octaves (C2..B5, MIDI 36..83 -> 65.4 Hz .. 987.8 Hz)
            for (int oct = 0; oct < 4; ++oct) {
                const int midi = 36 + oct * 12 + pc;
                const double freq = 440.0 * std::pow(2.0, (static_cast<double>(midi) - 69.0) / 12.0);
                if (freq >= fs_c * 0.45) continue;
                const double w = kTwoPi * freq / fs_c;
                const double coeff = 2.0 * std::cos(w);
                double s0 = 0.0;
                double s1 = 0.0;
                double s2 = 0.0;
                for (std::size_t i = 0; i < kBlockSize; ++i) {
                    s0 = (block[i] * hann[i]) + coeff * s1 - s2;
                    s2 = s1;
                    s1 = s0;
                }
                const double power = std::max(0.0, s1 * s1 + s2 * s2 - coeff * s1 * s2);
                p_sum += std::sqrt(power);
            }
            chroma_sum[static_cast<std::size_t>(pc)] += p_sum;
        }
        ++blocks_used;
    };

    for (std::size_t f = start_frame; f < total_frames; ++f) {
        const double l = sanitize(interleaved_lr[2u * f]);
        const double r = sanitize(interleaved_lr[2u * f + 1u]);
        decim_accum += 0.5 * (l + r);
        ++decim_cnt;
        if (decim_cnt >= decim) {
            block[block_pos++] = decim_accum / static_cast<double>(decim);
            decim_accum = 0.0;
            decim_cnt = 0;
            if (block_pos >= kBlockSize) {
                process_block();
                block_pos = 0;
            }
        }
    }

    if (blocks_used == 0) return out;

    double c_mean = 0.0;
    for (double& v : chroma_sum) {
        v /= static_cast<double>(blocks_used);
        c_mean += v;
    }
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
            double num = 0.0;
            double dc = 0.0;
            double dp = 0.0;
            for (int k = 0; k < 12; ++k) {
                const double cv = chroma_sum[static_cast<std::size_t>((tonic + k) % 12)] - c_mean;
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

    if (best_r <= 0.0) {
        return out;
    }

    out.pitch_class = best_pc;
    out.is_minor = best_minor;
    out.camelot_number = best_minor
        ? kMinorToCamelot[static_cast<std::size_t>(best_pc)]
        : kMajorToCamelot[static_cast<std::size_t>(best_pc)];
    out.camelot_letter = best_minor ? 'A' : 'B';
    const double sep = std::max(0.0, best_r - second_r);
    out.confidence = static_cast<float>(std::clamp(best_r * 0.65 + sep * 2.5, 0.0, 1.0));
    return out;
}

} // namespace

TrackIntroAnalysis analyze_intro_pcm(
    const float* interleaved_lr,
    std::size_t frames,
    double sample_rate_hz) {
    TrackIntroAnalysis result{};
    if (!interleaved_lr || frames == 0 || !std::isfinite(sample_rate_hz) ||
        sample_rate_hz < 8000.0 || sample_rate_hz > 384000.0) {
        return result;
    }

    result.valid = true;

    // 5 ms hops (~200 Hz) give crisp silence/beat timing and sub-0.3 BPM autocorrelation accuracy.
    const std::size_t hop_frames = std::max<std::size_t>(
        1u, static_cast<std::size_t>(std::lround(sample_rate_hz * 0.005)));
    const double hop_sec = static_cast<double>(hop_frames) / sample_rate_hz;
    const std::size_t num_hops = (frames + hop_frames - 1u) / hop_frames;

    std::vector<double> full_rms(num_hops, 0.0);
    std::vector<double> onset_flux(num_hops, 0.0);

    // K-weighting biquads (ITU-R BS.1770-4) for integrated LUFS over 100 ms blocks (20 hops of 5 ms)
    StereoBiquad k_shelf;
    k_shelf.set_highshelf(1681.974450955533, 3.999843853973347, 0.7071752369554196, sample_rate_hz);
    StereoBiquad k_hp;
    k_hp.set_highpass(38.13547087602444, 0.5003270373238773, sample_rate_hz);

    const std::size_t lufs_block_frames = std::max<std::size_t>(
        1u, static_cast<std::size_t>(std::lround(sample_rate_hz * 0.10)));
    std::vector<double> lufs_block_energies;
    lufs_block_energies.reserve(frames / lufs_block_frames + 1u);
    double lufs_sq_l = 0.0;
    double lufs_sq_r = 0.0;
    std::size_t lufs_accum = 0;

    // 2nd-order Butterworth bass LPF @ 120 Hz for clean kick/sub-bass onset extraction
    // (rejects mid-range chord/triad beating while passing 40..115 Hz kicks cleanly).
    StereoBiquad bass_lp;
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
            const double l = sanitize(interleaved_lr[2u * f]);
            const double r = sanitize(interleaved_lr[2u * f + 1u]);
            const double mid = 0.5 * (l + r);

            full_sq += l * l + r * r;
            double bl = mid;
            double br = 0.0;
            bass_lp.process(bl, br);
            bass_sq += bl * bl;

            double kl = l;
            double kr = r;
            k_shelf.process(kl, kr);
            k_hp.process(kl, kr);
            lufs_sq_l += kl * kl;
            lufs_sq_r += kr * kr;
            ++lufs_accum;
            if (lufs_accum >= lufs_block_frames) {
                const double inv_b = 1.0 / static_cast<double>(lufs_accum);
                lufs_block_energies.push_back((lufs_sq_l + lufs_sq_r) * inv_b);
                lufs_sq_l = 0.0;
                lufs_sq_r = 0.0;
                lufs_accum = 0;
            }
        }

        const double inv_n = 1.0 / static_cast<double>(std::max<std::size_t>(1u, count));
        const double f_rms = std::sqrt(full_sq * (0.5 * inv_n));
        const double b_rms = std::sqrt(bass_sq * inv_n);
        const double kick_flux = std::max(0.0, b_rms - prev_bass_rms);
        const double full_f = std::max(0.0, f_rms - prev_full_rms);

        full_rms[h] = f_rms;
        onset_flux[h] = kick_flux * 1.85 + full_f * 0.45;
        prev_bass_rms = b_rms;
        prev_full_rms = f_rms;
    }

    if (lufs_accum > 0) {
        const double inv_b = 1.0 / static_cast<double>(lufs_accum);
        lufs_block_energies.push_back((lufs_sq_l + lufs_sq_r) * inv_b);
    }

    // 1. Compute integrated K-weighted gated LUFS
    double abs_sum = 0.0;
    std::size_t abs_count = 0;
    for (double e : lufs_block_energies) {
        if (e > kLufsAbsGateEnergy) {
            abs_sum += e;
            ++abs_count;
        }
    }
    if (abs_count > 0) {
        const double rel_thresh = (abs_sum / static_cast<double>(abs_count)) * 0.1; // -10 LU
        double rel_sum = 0.0;
        std::size_t rel_count = 0;
        for (double e : lufs_block_energies) {
            if (e > kLufsAbsGateEnergy && e >= rel_thresh) {
                rel_sum += e;
                ++rel_count;
            }
        }
        const double mean_e = (rel_count > 0)
            ? (rel_sum / static_cast<double>(rel_count))
            : (abs_sum / static_cast<double>(abs_count));
        result.avg_lufs = std::clamp(-0.691 + 10.0 * std::log10(std::max(1e-12, mean_e)), -70.0, 0.0);
    } else {
        result.avg_lufs = -70.0;
    }

    // 2. Leading silence duration where frame RMS < -48 dBFS
    std::size_t first_nonsilent_hop = num_hops;
    for (std::size_t h = 0; h < num_hops; ++h) {
        if (full_rms[h] >= kSilenceRmsThreshold) {
            first_nonsilent_hop = h;
            break;
        }
    }

    if (first_nonsilent_hop >= num_hops) {
        const double total_sec = static_cast<double>(frames) / sample_rate_hz;
        result.intro_silence_sec = total_sec;
        result.first_beat_sec = total_sec;
        return result;
    }

    result.intro_silence_sec = static_cast<double>(first_nonsilent_hop) * hop_sec;

    // 3. First strong bass/onset beat offset >= intro_silence_sec
    double peak_onset = 0.0;
    for (std::size_t h = first_nonsilent_hop; h < num_hops; ++h) {
        peak_onset = std::max(peak_onset, onset_flux[h]);
    }

    std::size_t first_beat_hop = first_nonsilent_hop;
    if (peak_onset > 0.01) {
        const double beat_thresh = std::max(0.01, peak_onset * 0.35);
        for (std::size_t h = first_nonsilent_hop; h < num_hops; ++h) {
            if (onset_flux[h] < beat_thresh) continue;
            const double prev_v = (h > first_nonsilent_hop) ? onset_flux[h - 1u] : 0.0;
            const double next_v = (h + 1u < num_hops) ? onset_flux[h + 1u] : 0.0;
            if (onset_flux[h] >= prev_v && onset_flux[h] >= next_v) {
                first_beat_hop = h;
                break;
            }
        }
    }
    result.first_beat_sec = std::max(result.intro_silence_sec, static_cast<double>(first_beat_hop) * hop_sec);

    // 4. Autocorrelation BPM estimation on smoothed active non-silent onset flux
    //    5-hop (~25 ms) smoothing kernel aligns fractional beat periods (e.g. 124 BPM = 96.774 hops)
    //    and suppresses fast harmonic/window ripple before lag correlation.
    const std::size_t active_hops = num_hops - first_nonsilent_hop;
    const std::size_t min_window = static_cast<std::size_t>(std::lround(1.8 / hop_sec));
    const std::size_t max_window = static_cast<std::size_t>(std::lround(12.0 / hop_sec));
    const std::size_t window = std::min(active_hops, max_window);

    if (window >= min_window) {
        constexpr std::array<double, 5> kSmoothKernel = {0.10, 0.20, 0.40, 0.20, 0.10};
        std::vector<double> smooth_onset(window, 0.0);
        double mean = 0.0;
        for (std::size_t k = 0; k < window; ++k) {
            double acc = 0.0;
            for (int d = -2; d <= 2; ++d) {
                const std::ptrdiff_t idx = static_cast<std::ptrdiff_t>(k) + d;
                const std::size_t clamped = static_cast<std::size_t>(
                    std::clamp<std::ptrdiff_t>(idx, 0, static_cast<std::ptrdiff_t>(window) - 1));
                acc += onset_flux[first_nonsilent_hop + clamped] * kSmoothKernel[static_cast<std::size_t>(d + 2)];
            }
            smooth_onset[k] = acc;
            mean += acc;
        }
        mean /= static_cast<double>(window);

        if (mean >= 1e-4) {
            const std::size_t min_lag = std::max<std::size_t>(
                1u, static_cast<std::size_t>(std::floor(60.0 / (180.0 * hop_sec))));
            const std::size_t max_lag = std::min<std::size_t>(
                window / 2u, static_cast<std::size_t>(std::ceil(60.0 / (65.0 * hop_sec))));

            if (max_lag > min_lag + 2u) {
                std::vector<double> pos_corrs(max_lag + 1u, 0.0);
                double best_score = 0.0;
                double sum_scores = 0.0;
                int score_count = 0;
                std::size_t best_lag = min_lag;

                for (std::size_t lag = min_lag; lag <= max_lag; ++lag) {
                    double corr = 0.0;
                    const std::size_t pairs = window - lag;
                    for (std::size_t k = 0; k < pairs; ++k) {
                        const double a = smooth_onset[k] - mean;
                        const double b = smooth_onset[k + lag] - mean;
                        corr += a * b;
                    }
                    corr /= static_cast<double>(pairs);
                    const double pc = std::max(0.0, corr);
                    pos_corrs[lag] = pc;

                    const double cand_bpm = 60.0 / (static_cast<double>(lag) * hop_sec);
                    const double dist = (cand_bpm - 118.0) / 42.0;
                    const double prior = 0.72 + 0.28 * std::exp(-0.5 * dist * dist);
                    const double weighted = pc * prior;

                    sum_scores += weighted;
                    ++score_count;
                    if (weighted > best_score) {
                        best_score = weighted;
                        best_lag = lag;
                    }
                }

                if (score_count > 0 && best_score > 1e-7) {
                    const double avg = sum_scores / static_cast<double>(score_count);
                    const double ratio = best_score / std::max(1e-12, avg);
                    const double conf = std::clamp((ratio - 1.15) / 2.2, 0.0, 1.0);

                    double refined_lag = static_cast<double>(best_lag);
                    if (best_lag > min_lag && best_lag < max_lag) {
                        const double ym1 = pos_corrs[best_lag - 1u];
                        const double y0 = pos_corrs[best_lag];
                        const double yp1 = pos_corrs[best_lag + 1u];
                        const double denom = ym1 - 2.0 * y0 + yp1;
                        if (y0 > ym1 && y0 > yp1 && denom < -1e-12) {
                            const double delta = std::clamp(0.5 * (ym1 - yp1) / denom, -0.5, 0.5);
                            refined_lag += delta;
                        }
                    }

                    result.bpm = std::clamp(60.0 / (refined_lag * hop_sec), 65.0, 180.0);
                    result.bpm_conf = conf;
                }
            }
        }
    }

    // 5. 12-pitch-class Chromagram + Krumhansl-Schmuckler Key Detection over active audio
    const std::size_t first_nonsilent_frame = std::min(frames, first_nonsilent_hop * hop_frames);
    result.key = estimate_key_chromagram(interleaved_lr, first_nonsilent_frame, frames, sample_rate_hz);

    return result;
}

} // namespace betteram::core
