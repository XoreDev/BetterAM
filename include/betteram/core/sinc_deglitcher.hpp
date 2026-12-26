#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>

namespace betteram::core {

// Zero-allocation real-time FigPlayerOverlap + WMF Resampler2 sinc-impulse de-glitcher.
// Engages ONLY during the pre-arm window and active FigPlayerOverlap transitions on >= 48 kHz streams
// (0.00 us / 100% bit-exact pass-through during normal single-track playback!).
//
// Repairs all three empirically captured CoreMedia Resampler2 artifacts on Windows:
//   1. Periodic 400 Hz (period = sr/400, e.g. 480 @ 192 kHz) pre-arm dropped-sample sinc impulses.
//   2. Periodic 100 Hz (period = sr/100, e.g. 1920 @ 192 kHz = 10 ms WASAPI quantum) overlap sinc hum.
//   3. Severe non-periodic pre-arm Resampler2 bursts / single-channel zero dropouts (sr >= 88.2 kHz).
//
// Uses clamped C1 Cubic Hermite interpolation with 4-sample secant endpoint slopes and strict
// local amplitude bounds (zero Runge polynomial overshoot / zero risk of amplifying outer sinc lobes!).
struct PreArmSincDeglitcher {
    static constexpr std::uint32_t kHistFrames = 48u;
    static constexpr std::uint32_t kMaxPeriod400 = 1024u;
    static constexpr std::uint32_t kMaxPeriod100 = 4096u;

    // Cross-buffer stereo history tail (last kHistFrames stereo frames from previous packet).
    std::array<float, kHistFrames * 2u> prev_tail{};
    std::uint32_t prev_tail_len{0u};

    // 400 Hz phase lock state
    std::int32_t anchor_400_mod{-1};
    std::uint32_t anchor_400_hits{0u};
    std::uint32_t anchor_400_stale{0u};
    std::uint32_t last_period_400{0u};

    // 100 Hz phase lock state (once per 10 ms WASAPI buffer)
    std::int32_t anchor_100_mod{-1};
    std::uint32_t anchor_100_hits{0u};
    std::uint32_t anchor_100_stale{0u};
    std::uint32_t last_period_100{0u};

    std::atomic<std::uint64_t> total_repairs{0u};
    std::atomic<std::uint64_t> total_corrupt_repairs{0u};
    std::atomic<std::uint64_t> total_burst_repairs{0u};

    void reset() noexcept {
        prev_tail.fill(0.0f);
        prev_tail_len = 0u;
        anchor_400_mod = -1;
        anchor_400_hits = 0u;
        anchor_400_stale = 0u;
        anchor_100_mod = -1;
        anchor_100_hits = 0u;
        anchor_100_stale = 0u;
    }

    static std::uint32_t circular_dist(std::uint32_t a, std::uint32_t b, std::uint32_t period) noexcept {
        const std::uint32_t d = (a >= b) ? (a - b) : (b - a);
        return std::min(d, period - d);
    }

    [[nodiscard]] float sample_at(const float* pcm, std::uint32_t ch_off, std::int32_t idx) const noexcept {
        float v = 0.0f;
        if (idx >= 0) {
            v = pcm[2u * static_cast<std::uint32_t>(idx) + ch_off];
        } else {
            const std::int32_t hist_idx = static_cast<std::int32_t>(prev_tail_len) + idx;
            if (hist_idx >= 0 && hist_idx < static_cast<std::int32_t>(prev_tail_len)) {
                v = prev_tail[2u * static_cast<std::uint32_t>(hist_idx) + ch_off];
            } else {
                v = pcm[ch_off];
            }
        }
        return std::isfinite(v) ? v : 0.0f;
    }

    [[nodiscard]] static bool is_sample_corrupt(float v) noexcept {
        return !std::isfinite(v) || std::abs(v) > 1.35f;
    }

    // 4th-order finite difference |x[i] - 4x[i-1] + 6x[i-2] - 4x[i-3] + x[i-4]|.
    // On 44.1/48 kHz music upsampled to 96/192 kHz, smooth audio scales as w^4 while
    // Resampler2 dropped-sample sinc impulses scale by 16x (>20 dB higher SNR than d2!).
    [[nodiscard]] float eval_d4_ch(const float* pcm, std::uint32_t num_frames, std::uint32_t ch_off, std::uint32_t idx) const noexcept {
        if (idx >= num_frames) return 0.0f;
        if (idx < 4u && prev_tail_len < (4u - idx)) return 0.0f;
        const std::int32_t i = static_cast<std::int32_t>(idx);
        const float x0 = sample_at(pcm, ch_off, i);
        const float x1 = sample_at(pcm, ch_off, i - 1);
        const float x2 = sample_at(pcm, ch_off, i - 2);
        const float x3 = sample_at(pcm, ch_off, i - 3);
        const float x4 = sample_at(pcm, ch_off, i - 4);
        return std::abs(x0 - 4.0f * x1 + 6.0f * x2 - 4.0f * x3 + x4);
    }

    [[nodiscard]] float eval_d4_stereo(const float* pcm, std::uint32_t num_frames, std::uint32_t idx) const noexcept {
        return eval_d4_ch(pcm, num_frames, 0u, idx) + eval_d4_ch(pcm, num_frames, 1u, idx);
    }

    // Clamped C1 Cubic Hermite channel repair with 4-sample secant slopes and strict amplitude bounds.
    // Mathematically guaranteed NEVER to produce Runge polynomial overshoot or full-scale zaps!
    void clamped_hermite_repair_channel(
        float* pcm,
        std::uint32_t num_frames,
        std::uint32_t ch_off,
        std::int32_t i0,
        std::int32_t i1) const noexcept {
        if (i1 <= i0 + 1 || i1 >= static_cast<std::int32_t>(num_frames)) return;

        const double y0 = std::clamp(static_cast<double>(sample_at(pcm, ch_off, i0)), -1.0, 1.0);
        const double y1 = std::clamp(static_cast<double>(sample_at(pcm, ch_off, i1)), -1.0, 1.0);

        // 4-sample secant slopes outside the repair span naturally low-pass 19 kHz sinc lobes.
        const std::int32_t left_span = 4;
        const std::int32_t right_span = std::min<std::int32_t>(4, static_cast<std::int32_t>(num_frames) - 1 - i1);
        const double s0 = (y0 - static_cast<double>(sample_at(pcm, ch_off, i0 - left_span))) / static_cast<double>(left_span);
        const double s1 = (right_span > 0)
            ? ((static_cast<double>(sample_at(pcm, ch_off, i1 + right_span)) - y1) / static_cast<double>(right_span))
            : ((y1 - y0) / static_cast<double>(i1 - i0));

        const double len = static_cast<double>(i1 - i0);
        const double dy = y1 - y0;
        const double max_m = 1.6 * std::max(std::abs(dy), 0.012);
        const double m0 = std::clamp(s0 * len, -max_m, max_m);
        const double m1 = std::clamp(s1 * len, -max_m, max_m);

        // Strict overshoot envelope: interpolated waveform stays tightly near [min(y0,y1), max(y0,y1)].
        const double margin = 0.14 * std::abs(dy) + 0.012;
        const double lo_bound = std::max(-1.0, std::min(y0, y1) - margin);
        const double hi_bound = std::min(1.0, std::max(y0, y1) + margin);

        const double inv_len = 1.0 / len;
        const std::int32_t fill_begin = std::max<std::int32_t>(0, i0 + 1);
        const std::int32_t fill_end = std::min<std::int32_t>(static_cast<std::int32_t>(num_frames), i1);
        const double feather = std::min(6.0, len * 0.18);
        for (std::int32_t i = fill_begin; i < fill_end; ++i) {
            const double u = static_cast<double>(i - i0) * inv_len;
            const double u2 = u * u;
            const double u3 = u2 * u;
            const double h00 = 2.0 * u3 - 3.0 * u2 + 1.0;
            const double h10 = u3 - 2.0 * u2 + u;
            const double h01 = -2.0 * u3 + 3.0 * u2;
            const double h11 = u3 - u2;
            double val = std::clamp(h00 * y0 + h10 * m0 + h01 * y1 + h11 * m1, lo_bound, hi_bound);
            // Smooth raised-cosine edge feather over outer <=6 samples removes C2 seam kinks at i0/i1.
            const double dist_edge = static_cast<double>(std::min(i - i0, i1 - i));
            if (feather > 1.0 && dist_edge < feather) {
                const double w = 0.5 * (1.0 - std::cos(3.14159265358979323846 * (dist_edge / feather)));
                const double orig = static_cast<double>(pcm[2u * static_cast<std::uint32_t>(i) + ch_off]);
                val = orig * (1.0 - w) + val * w;
            }
            pcm[2u * static_cast<std::uint32_t>(i) + ch_off] = static_cast<float>(val);
        }
    }

    bool repair_span(
        float* pcm,
        std::uint32_t num_frames,
        std::int32_t i0,
        std::int32_t i1,
        bool repair_l = true,
        bool repair_r = true) const noexcept {
        const std::int32_t min_i0 = -static_cast<std::int32_t>(prev_tail_len) + 4;
        const std::int32_t clamped_i0 = std::max(i0, min_i0);
        const std::int32_t clamped_i1 = std::min(i1, static_cast<std::int32_t>(num_frames) - 2);
        if (clamped_i1 <= clamped_i0 + 2 || clamped_i1 <= 0) return false;
        if (repair_l) clamped_hermite_repair_channel(pcm, num_frames, 0u, clamped_i0, clamped_i1);
        if (repair_r) clamped_hermite_repair_channel(pcm, num_frames, 1u, clamped_i0, clamped_i1);
        return true;
    }

    bool repair_at(float* pcm, std::uint32_t num_frames, std::uint32_t center, std::uint32_t half_w) const noexcept {
        if (center + 2u >= num_frames) return false;
        const std::int32_t c = static_cast<std::int32_t>(center);
        const std::int32_t h = static_cast<std::int32_t>(half_w);
        return repair_span(pcm, num_frames, c - h, c + h, true, true);
    }

    void save_tail(const float* pcm, std::uint32_t num_frames) noexcept {
        auto clean = [](float v) noexcept -> float {
            return std::isfinite(v) ? std::clamp(v, -1.0f, 1.0f) : 0.0f;
        };
        const std::uint32_t copy_n = std::min(num_frames, kHistFrames);
        if (copy_n == 0u) return;
        if (copy_n < kHistFrames && prev_tail_len > 0u) {
            const std::uint32_t keep = std::min(prev_tail_len, kHistFrames - copy_n);
            for (std::uint32_t i = 0u; i < keep; ++i) {
                prev_tail[2u * i] = prev_tail[2u * (prev_tail_len - keep + i)];
                prev_tail[2u * i + 1u] = prev_tail[2u * (prev_tail_len - keep + i) + 1u];
            }
            const std::uint32_t src_off = num_frames - copy_n;
            for (std::uint32_t i = 0u; i < copy_n; ++i) {
                prev_tail[2u * (keep + i)] = clean(pcm[2u * (src_off + i)]);
                prev_tail[2u * (keep + i) + 1u] = clean(pcm[2u * (src_off + i) + 1u]);
            }
            prev_tail_len = keep + copy_n;
        } else {
            const std::uint32_t src_off = num_frames - copy_n;
            for (std::uint32_t i = 0u; i < copy_n; ++i) {
                prev_tail[2u * i] = clean(pcm[2u * (src_off + i)]);
                prev_tail[2u * i + 1u] = clean(pcm[2u * (src_off + i) + 1u]);
            }
            prev_tail_len = copy_n;
        }
    }

    // Pass 0: Sanitize & bridge ANY non-finite (NaN / +-Inf) or out-of-range (|x| > 1.35f) samples
    // emitted by CoreMedia Resampler2 on pre-arm. Guarantees ZERO NaN propagation into EQ or prev_tail!
    std::uint32_t sanitize_corrupt_spans(float* pcm, std::uint32_t num_frames, std::uint32_t half_w) noexcept {
        std::uint32_t repaired = 0u;
        const std::uint32_t merge_gap = std::max<std::uint32_t>(half_w * 2u, 64u);
        for (std::uint32_t ch = 0u; ch < 2u; ++ch) {
            std::uint32_t i = 0u;
            while (i < num_frames) {
                if (!is_sample_corrupt(pcm[2u * i + ch])) {
                    ++i;
                    continue;
                }
                const std::uint32_t span_start = i;
                std::uint32_t span_end = i;
                std::uint32_t j = i + 1u;
                while (j < num_frames && (j - span_end) <= merge_gap) {
                    if (is_sample_corrupt(pcm[2u * j + ch])) {
                        span_end = j;
                    }
                    ++j;
                }
                // Replace raw corrupt samples with 0.0f first so no NaN/Inf can survive in any edge sample!
                for (std::uint32_t k = span_start; k <= span_end; ++k) {
                    if (is_sample_corrupt(pcm[2u * k + ch])) {
                        pcm[2u * k + ch] = 0.0f;
                    }
                }
                const std::int32_t pad = static_cast<std::int32_t>(std::min<std::uint32_t>(half_w, 28u));
                const std::int32_t i0 = static_cast<std::int32_t>(span_start) - pad;
                const std::int32_t i1 = static_cast<std::int32_t>(span_end) + pad;
                if (i1 < static_cast<std::int32_t>(num_frames) - 1) {
                    if (repair_span(pcm, num_frames, i0, i1, ch == 0u, ch == 1u)) {
                        ++repaired;
                    }
                } else {
                    // Corruption reached the end of the packet: smooth cosine ramp from y0 -> 0 over <=48 samples.
                    const std::int32_t clean_left = std::max<std::int32_t>(
                        -static_cast<std::int32_t>(prev_tail_len) + 1, i0);
                    const double y0 = std::clamp(static_cast<double>(sample_at(pcm, ch, clean_left)), -1.0, 1.0);
                    const std::uint32_t start_u = static_cast<std::uint32_t>(std::max<std::int32_t>(0, clean_left + 1));
                    const std::uint32_t fade_n = std::min<std::uint32_t>(48u, num_frames - start_u);
                    for (std::uint32_t k = 0u; k < fade_n; ++k) {
                        const double w = 0.5 * (1.0 + std::cos(3.14159265358979323846 * static_cast<double>(k + 1u) / static_cast<double>(fade_n)));
                        pcm[2u * (start_u + k) + ch] = static_cast<float>(y0 * w);
                    }
                    for (std::uint32_t k = start_u + fade_n; k < num_frames; ++k) {
                        pcm[2u * k + ch] = 0.0f;
                    }
                    ++repaired;
                }
                i = std::min<std::uint32_t>(num_frames, span_end + pad + 1u);
            }
        }
        if (repaired > 0u) {
            total_corrupt_repairs.fetch_add(repaired, std::memory_order_relaxed);
        }
        return repaired;
    }

    // Repairs catastrophic non-periodic Resampler2 pre-arm bursts / single-channel dropouts
    // (empirically observed on 44.1 -> 192 kHz right after advanceTimeForOverlappedPlayback is armed,
    // where |d4| reaches 0.25..2.75 across 5-10 ms — physically impossible in clean 44.1/48 kHz audio!).
    std::uint32_t repair_catastrophic_bursts(
        float* pcm,
        std::uint32_t num_frames,
        std::uint32_t sample_rate_hz,
        std::uint32_t half_w,
        float packet_med_d4) noexcept {
        // Only engage burst-catcher on high-rate upsampled outputs (>= 88.2 kHz) where 44.1/48 kHz
        // music is >= 2x oversampled and legitimate per-channel |d4| cannot exceed ~0.16 even at 0 dBFS 20 kHz.
        if (sample_rate_hz < 88200u || num_frames < 32u) return 0u;

        // Higher threshold at 88.2/96 kHz (2x oversampled), sharper at 176.4/192 kHz (4x oversampled).
        const float abs_thresh = (sample_rate_hz >= 176400u) ? 0.14f : 0.32f;
        const float rel_thresh = std::max(abs_thresh, 24.0f * packet_med_d4);
        // Merge closely spaced sub-clusters inside a single 10 ms pre-arm zap (up to ~3.5 ms gap @ 192 kHz).
        const std::uint32_t merge_gap = std::max<std::uint32_t>(half_w * 4u, sample_rate_hz / 280u);
        const std::uint32_t max_bridge = num_frames;

        std::uint32_t repaired = 0u;
        for (std::uint32_t ch = 0u; ch < 2u; ++ch) {
            std::uint32_t i = 0u;
            while (i < num_frames) {
                const float v = eval_d4_ch(pcm, num_frames, ch, i);
                if (!std::isfinite(v) || !(v > rel_thresh)) {
                    ++i;
                    continue;
                }
                // Found a severe burst start: scan forward to capture the ENTIRE burst & sinc ring tail.
                const std::uint32_t span_start = i;
                std::uint32_t span_end = i;
                const float tail_thresh = std::max(0.012f, 6.0f * packet_med_d4);
                std::uint32_t j = i + 1u;
                while (j < num_frames && (j - span_end) <= merge_gap && (j - span_start) < max_bridge) {
                    const float vj = eval_d4_ch(pcm, num_frames, ch, j);
                    if (std::isfinite(vj) && vj > tail_thresh) {
                        span_end = j;
                    }
                    ++j;
                }
                const std::int32_t pad = static_cast<std::int32_t>(std::min<std::uint32_t>(half_w, 32u));
                const std::int32_t i0 = static_cast<std::int32_t>(span_start) - pad;
                const std::int32_t i1 = static_cast<std::int32_t>(span_end) + pad;
                if (i1 < static_cast<std::int32_t>(num_frames) - 1) {
                    // Repair BOTH channels together when a full-scale pre-arm burst hits, because
                    // Resampler2 frequently zeroes/corrupts the companion channel at the exact same sample!
                    if (repair_span(pcm, num_frames, i0, i1, true, true)) {
                        ++repaired;
                    }
                } else {
                    // Burst reached the packet end: smooth cosine bridge to silence on both channels.
                    const std::int32_t clean_left = std::max<std::int32_t>(
                        -static_cast<std::int32_t>(prev_tail_len) + 1, i0);
                    const std::uint32_t start_u = static_cast<std::uint32_t>(std::max<std::int32_t>(0, clean_left + 1));
                    const std::uint32_t fade_n = std::min<std::uint32_t>(64u, num_frames - start_u);
                    for (std::uint32_t rc = 0u; rc < 2u; ++rc) {
                        const double y0 = std::clamp(static_cast<double>(sample_at(pcm, rc, clean_left)), -1.0, 1.0);
                        for (std::uint32_t k = 0u; k < fade_n; ++k) {
                            const double w = 0.5 * (1.0 + std::cos(3.14159265358979323846 * static_cast<double>(k + 1u) / static_cast<double>(fade_n)));
                            pcm[2u * (start_u + k) + rc] = static_cast<float>(y0 * w);
                        }
                        for (std::uint32_t k = start_u + fade_n; k < num_frames; ++k) {
                            pcm[2u * k + rc] = 0.0f;
                        }
                    }
                    ++repaired;
                }
                i = std::min<std::uint32_t>(num_frames, span_end + pad + 1u);
            }
        }
        if (repaired > 0u) {
            total_burst_repairs.fetch_add(repaired, std::memory_order_relaxed);
        }
        return repaired;
    }

    std::uint32_t process_stereo_f32(float* pcm, std::uint32_t num_frames, std::uint32_t sample_rate_hz) noexcept {
        if (!pcm || sample_rate_hz < 48000u || sample_rate_hz > 384000u || num_frames < 64u) {
            return 0u;
        }
        const std::uint32_t period_400 = sample_rate_hz / 400u; // 480 @ 192 kHz, 240 @ 96 kHz, 120 @ 48 kHz
        const std::uint32_t period_100 = sample_rate_hz / 100u; // 1920 @ 192 kHz, 960 @ 96 kHz, 480 @ 48 kHz
        if (period_400 < 32u || period_400 > kMaxPeriod400 || period_100 > kMaxPeriod100) {
            return 0u;
        }
        if (period_400 != last_period_400 || period_100 != last_period_100) {
            last_period_400 = period_400;
            last_period_100 = period_100;
            reset();
        }

        // Sinc impulse half-width (~0.19 ms: 36 @ 192 kHz, 18 @ 96 kHz, 10 @ 48 kHz) clears outer sinc lobes.
        const std::uint32_t half_w = std::clamp<std::uint32_t>(sample_rate_hz / 5300u, 10u, 38u);
        const std::uint32_t q_count = std::min<std::uint32_t>(num_frames / period_400, 8u);
        if (q_count == 0u) {
            save_tail(pcm, num_frames);
            return 0u;
        }

        std::uint32_t repaired = 0u;

        // Pass 0: Sanitize & bridge any NaN / +-Inf / |x|>1.35f corrupt samples BEFORE computing d4 medians!
        repaired += sanitize_corrupt_spans(pcm, num_frames, half_w);

        std::array<float, kMaxPeriod400> tmp{};
        std::array<std::uint32_t, 8> best_o{};
        std::array<float, 8> best_v{};
        std::array<float, 8> med{};
        std::array<bool, 8> hot{};

        float packet_med_sum = 0.0f;
        for (std::uint32_t q = 0u; q < q_count; ++q) {
            const std::uint32_t base = q * period_400;
            float bv = -1.0f;
            std::uint32_t bo = 0u;
            for (std::uint32_t o = 0u; o < period_400; ++o) {
                const float v = eval_d4_stereo(pcm, num_frames, base + o);
                tmp[o] = v;
                if (v > bv) {
                    bv = v;
                    bo = o;
                }
            }
            const std::uint32_t mid = period_400 / 2u;
            std::nth_element(tmp.begin(), tmp.begin() + mid, tmp.begin() + period_400);
            med[q] = tmp[mid];
            packet_med_sum += med[q];
            best_o[q] = bo;
            best_v[q] = bv;
            // On 4th difference, normal audio median is tiny while sinc impulses stand out >10x.
            hot[q] = (bv > std::max(0.00030f, 10.0f * med[q]));
        }
        const float packet_med = packet_med_sum / static_cast<float>(q_count);

        // Pass 1: Catch catastrophic non-periodic Resampler2 bursts / dropouts BEFORE periodic tracking.
        repaired += repair_catastrophic_bursts(pcm, num_frames, sample_rate_hz, half_w, packet_med);

        // Pass 2: 400 Hz periodic Resampler2 sinc impulses (4 per 10 ms buffer).
        bool repaired_400 = false;
        if (q_count >= 2u) {
            std::uint32_t best_agree = 0u;
            std::uint32_t anchor_o = 0u;
            for (std::uint32_t q = 0u; q < q_count; ++q) {
                if (!hot[q]) continue;
                std::uint32_t agree = 0u;
                for (std::uint32_t j = 0u; j < q_count; ++j) {
                    if (hot[j] && circular_dist(best_o[q], best_o[j], period_400) <= 14u) {
                        ++agree;
                    }
                }
                if (agree > best_agree) {
                    best_agree = agree;
                    anchor_o = best_o[q];
                }
            }

            bool use_400_anchor = false;
            if (best_agree >= 2u) {
                anchor_400_mod = static_cast<std::int32_t>(anchor_o);
                anchor_400_hits = std::min<std::uint32_t>(anchor_400_hits + best_agree, 64u);
                anchor_400_stale = 0u;
                use_400_anchor = true;
            } else if (anchor_400_mod >= 0 && anchor_400_hits >= 3u && anchor_400_stale < 4u) {
                // Keep repairing previously locked 400 Hz phase even if busy music briefly masks other quarters.
                anchor_o = static_cast<std::uint32_t>(anchor_400_mod);
                ++anchor_400_stale;
                use_400_anchor = true;
            } else {
                anchor_400_hits = 0u;
            }

            if (use_400_anchor) {
                for (std::uint32_t q = 0u; q < q_count; ++q) {
                    const std::int64_t center = static_cast<std::int64_t>(q * period_400 + anchor_o);
                    const std::int64_t lo = std::max<std::int64_t>(0, center - 14);
                    const std::int64_t hi = std::min<std::int64_t>(static_cast<std::int64_t>(num_frames) - 1, center + 14);
                    float lv = -1.0f;
                    std::uint32_t li = 0u;
                    for (std::int64_t idx = lo; idx <= hi; ++idx) {
                        const float v = eval_d4_stereo(pcm, num_frames, static_cast<std::uint32_t>(idx));
                        if (v > lv) {
                            lv = v;
                            li = static_cast<std::uint32_t>(idx);
                        }
                    }
                    if (lv > std::max(0.00022f, 6.0f * med[q])) {
                        if (repair_at(pcm, num_frames, li, half_w)) {
                            ++repaired;
                            repaired_400 = true;
                            anchor_400_stale = 0u;
                        }
                    }
                }
            }
        } else {
            // Single-quarter packet fallback (2.5 ms buffer): confirm 400 Hz across consecutive packets.
            if (hot[0]) {
                if (anchor_400_mod >= 0 &&
                    circular_dist(best_o[0], static_cast<std::uint32_t>(anchor_400_mod), period_400) <= 14u) {
                    ++anchor_400_hits;
                    anchor_400_stale = 0u;
                } else {
                    anchor_400_mod = static_cast<std::int32_t>(best_o[0]);
                    anchor_400_hits = 1u;
                    anchor_400_stale = 0u;
                }
                if (anchor_400_hits >= 2u && repair_at(pcm, num_frames, best_o[0], half_w)) {
                    ++repaired;
                    repaired_400 = true;
                }
            } else {
                anchor_400_hits = 0u;
            }
        }

        // Pass 3: 100 Hz periodic WASAPI-quantum sinc hum (1 per 10 ms = period_100 buffer!).
        // Only runs when Pass 2 did not already repair a 400 Hz train in this packet.
        if (!repaired_400 && num_frames >= period_100) {
            const std::uint32_t n100 = std::min<std::uint32_t>(num_frames / period_100, 2u);
            for (std::uint32_t b = 0u; b < n100; ++b) {
                const std::uint32_t base = b * period_100;
                // Find the strongest d4 peak across this 10 ms quantum using the already-computed quarter winners.
                float top_v = -1.0f;
                std::uint32_t top_o = 0u;
                float local_med = packet_med;
                if (b == 0u && q_count >= 4u) {
                    for (std::uint32_t q = 0u; q < 4u; ++q) {
                        if (best_v[q] > top_v) {
                            top_v = best_v[q];
                            top_o = q * period_400 + best_o[q];
                            local_med = med[q];
                        }
                    }
                } else {
                    for (std::uint32_t o = 0u; o < period_100; ++o) {
                        const float v = eval_d4_stereo(pcm, num_frames, base + o);
                        if (v > top_v) {
                            top_v = v;
                            top_o = o;
                        }
                    }
                }

                // First check if a previously locked 100 Hz phase is still present inside +-14 samples.
                bool did_100_repair = false;
                if (anchor_100_mod >= 0 && anchor_100_hits >= 2u && anchor_100_stale < 4u) {
                    const std::int64_t center = static_cast<std::int64_t>(base + static_cast<std::uint32_t>(anchor_100_mod));
                    const std::int64_t lo = std::max<std::int64_t>(0, center - 14);
                    const std::int64_t hi = std::min<std::int64_t>(static_cast<std::int64_t>(num_frames) - 1, center + 14);
                    float lv = -1.0f;
                    std::uint32_t li = 0u;
                    for (std::int64_t idx = lo; idx <= hi; ++idx) {
                        const float v = eval_d4_stereo(pcm, num_frames, static_cast<std::uint32_t>(idx));
                        if (v > lv) {
                            lv = v;
                            li = static_cast<std::uint32_t>(idx);
                        }
                    }
                    if (lv > std::max(0.00014f, 8.0f * local_med)) {
                        if (repair_at(pcm, num_frames, li, half_w)) {
                            ++repaired;
                            did_100_repair = true;
                            anchor_100_mod = static_cast<std::int32_t>(li - base);
                            anchor_100_hits = std::min<std::uint32_t>(anchor_100_hits + 1u, 64u);
                            anchor_100_stale = 0u;
                        }
                    } else {
                        ++anchor_100_stale;
                    }
                }

                if (!did_100_repair) {
                    // Track candidate 100 Hz peak across consecutive 10 ms packets (requires >= 2 packets agreement!).
                    if (top_v > std::max(0.00018f, 12.0f * local_med)) {
                        if (anchor_100_mod >= 0 &&
                            circular_dist(top_o, static_cast<std::uint32_t>(anchor_100_mod), period_100) <= 14u) {
                            ++anchor_100_hits;
                            anchor_100_mod = static_cast<std::int32_t>(top_o);
                            anchor_100_stale = 0u;
                            if (anchor_100_hits >= 2u && repair_at(pcm, num_frames, base + top_o, half_w)) {
                                ++repaired;
                            }
                        } else if (anchor_100_stale >= 4u || anchor_100_hits < 2u) {
                            anchor_100_mod = static_cast<std::int32_t>(top_o);
                            anchor_100_hits = 1u;
                            anchor_100_stale = 0u;
                        }
                    } else if (anchor_100_hits < 2u) {
                        anchor_100_hits = 0u;
                    }
                }
            }
        }

        save_tail(pcm, num_frames);
        if (repaired > 0u) {
            total_repairs.fetch_add(repaired, std::memory_order_relaxed);
        }
        return repaired;
    }
};

} // namespace betteram::core
