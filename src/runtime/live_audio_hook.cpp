#include "live_audio_hook.hpp"

#include "betteram/core/autoeq_importer.hpp"
#include "betteram/core/dj_automix_dsp.hpp"
#include "betteram/core/mixtape_recorder.hpp"
#include "betteram/core/neural_sing_engine.hpp"
#include "betteram/core/playback_effects_dsp.hpp"
#include "betteram/core/silent_start_oracle.hpp"
#include "betteram/core/sinc_deglitcher.hpp"
#include "runtime/avcf_overlap_hook.hpp"
#include "win/karaoke_mic_studio.hpp"
#include "win/sing_model_manager.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <audioclient.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <numbers>
#include <sstream>
#include <thread>
#include <unordered_map>

namespace betteram::runtime {

namespace {

using Microsoft::WRL::ComPtr;

constexpr double kPi = std::numbers::pi_v<double>;

// Analytical biquad magnitude response (dB) at frequency f_hz for live EQ curve visualization.
double eval_biquad_mag_db(const betteram::core::EqBandSpec& spec, double f_hz, double fs) noexcept {
    if (spec.type == betteram::core::BiquadType::Bypass || std::abs(spec.gain_db) < 1e-4 || fs <= 0.0) {
        return 0.0;
    }
    const double f0 = std::clamp(spec.freq_hz, 10.0, fs * 0.48);
    const double q = std::clamp(spec.q, 0.1, 24.0);
    const double w0 = 2.0 * kPi * f0 / fs;
    const double cw0 = std::cos(w0);
    const double sw0 = std::sin(w0);
    const double alpha = sw0 / (2.0 * q);
    const double a = std::pow(10.0, std::clamp(spec.gain_db, -24.0, 24.0) / 40.0);

    double b0 = 1.0, b1 = 0.0, b2 = 0.0, a0 = 1.0, a1 = 0.0, a2 = 0.0;
    switch (spec.type) {
        case betteram::core::BiquadType::Peaking:
            b0 = 1.0 + alpha * a;
            b1 = -2.0 * cw0;
            b2 = 1.0 - alpha * a;
            a0 = 1.0 + alpha / a;
            a1 = -2.0 * cw0;
            a2 = 1.0 - alpha / a;
            break;
        case betteram::core::BiquadType::LowShelf: {
            const double t = 2.0 * std::sqrt(a) * alpha;
            b0 = a * ((a + 1.0) - (a - 1.0) * cw0 + t);
            b1 = 2.0 * a * ((a - 1.0) - (a + 1.0) * cw0);
            b2 = a * ((a + 1.0) - (a - 1.0) * cw0 - t);
            a0 = (a + 1.0) + (a - 1.0) * cw0 + t;
            a1 = -2.0 * ((a - 1.0) + (a + 1.0) * cw0);
            a2 = (a + 1.0) + (a - 1.0) * cw0 - t;
            break;
        }
        case betteram::core::BiquadType::HighShelf: {
            const double t = 2.0 * std::sqrt(a) * alpha;
            b0 = a * ((a + 1.0) + (a - 1.0) * cw0 + t);
            b1 = -2.0 * a * ((a - 1.0) + (a + 1.0) * cw0);
            b2 = a * ((a + 1.0) + (a - 1.0) * cw0 - t);
            a0 = (a + 1.0) - (a - 1.0) * cw0 + t;
            a1 = 2.0 * ((a - 1.0) - (a + 1.0) * cw0);
            a2 = (a + 1.0) - (a - 1.0) * cw0 - t;
            break;
        }
        default:
            return 0.0;
    }

    b0 /= a0; b1 /= a0; b2 /= a0; a1 /= a0; a2 /= a0;
    const double w = 2.0 * kPi * f_hz / fs;
    const double c1 = std::cos(w);
    const double s1 = std::sin(w);
    const double c2 = std::cos(2.0 * w);
    const double s2 = std::sin(2.0 * w);

    const double nr = b0 + b1 * c1 + b2 * c2;
    const double ni = -(b1 * s1 + b2 * s2);
    const double dr = 1.0 + a1 * c1 + a2 * c2;
    const double di = -(a1 * s1 + a2 * s2);
    const double mag2 = (nr * nr + ni * ni) / std::max(1e-18, dr * dr + di * di);
    return 10.0 * std::log10(std::max(1e-12, mag2));
}

struct StreamMeta {
    std::uint32_t sample_rate_hz{48000};
    std::uint16_t bit_depth{32};
    std::uint16_t channels{2};
    bool is_ieee_float{true};
    BYTE* last_buffer{nullptr};
    std::uint32_t last_frames{0};
    std::uint64_t stream_seq{0};          // Monotonic creation order: older = Deck A, newer = Deck B
    std::uint64_t last_active_tick_ms{0}; // Last non-silent ReleaseBuffer timestamp
};

// Fixed-capacity lock-free render-stream slot so hooked_get_buffer & hooked_release_buffer
// NEVER acquire a mutex or allocate heap memory on the real-time WASAPI audio thread!
struct TrackedRenderStream {
    std::atomic<void*> render_ptr{nullptr};
    std::atomic<void*> client_ptr{nullptr};
    std::atomic<std::uint64_t> stream_seq{0};
    std::atomic<std::uint64_t> last_active_tick_ms{0};
    std::atomic<std::uint32_t> sample_rate_hz{48000};
    std::atomic<std::uint16_t> bit_depth{32};
    std::atomic<std::uint16_t> channels{2};
    std::atomic<bool> is_ieee_float{true};
    std::atomic<bool> stopped{false};
    std::atomic<BYTE*> last_buffer{nullptr};
    std::atomic<std::uint32_t> last_frames{0};
};

constexpr std::size_t kMaxTrackedStreams = 32u;

// Lightweight zero-allocation real-time dual-stream DSP for native FigPlayerOverlap dual WASAPI streams:
// - Phase-coherent 4th-order Linkwitz-Riley (LR4, 24 dB/oct) 3-band crossover (LOW <220 Hz, MID 220..2800 Hz, HIGH >2800 Hz)
// - Smooth bass-swap around overlap midpoint (Deck A LOW drops out as Deck B LOW opens in)
// - Mid-Side adaptive anti-vocal-clash ducking (Deck B center vocal band ducks Deck A center MID while preserving stereo sides)
// Deck A and Deck B own completely separate filter instances -> zero lock contention and zero heap allocations on audio threads.
struct DualStreamMixDsp {
    struct Bq {
        double b0{1.0}, b1{0.0}, b2{0.0}, a1{0.0}, a2{0.0};
        double z1_l{0.0}, z2_l{0.0};
        double z1_r{0.0}, z2_r{0.0};

        void reset() noexcept { z1_l = z2_l = z1_r = z2_r = 0.0; }

        void set_lowpass(double f0, double fs, double q = 0.7071067811865475) noexcept {
            const double fc = std::clamp(f0, 20.0, fs * 0.45);
            const double w0 = 2.0 * kPi * fc / fs;
            const double cw = std::cos(w0);
            const double alpha = std::sin(w0) / (2.0 * q);
            const double a0 = 1.0 + alpha;
            b0 = ((1.0 - cw) * 0.5) / a0;
            b1 = (1.0 - cw) / a0;
            b2 = b0;
            a1 = (-2.0 * cw) / a0;
            a2 = (1.0 - alpha) / a0;
        }

        void set_highpass(double f0, double fs, double q = 0.7071067811865475) noexcept {
            const double fc = std::clamp(f0, 20.0, fs * 0.45);
            const double w0 = 2.0 * kPi * fc / fs;
            const double cw = std::cos(w0);
            const double alpha = std::sin(w0) / (2.0 * q);
            const double a0 = 1.0 + alpha;
            b0 = ((1.0 + cw) * 0.5) / a0;
            b1 = -(1.0 + cw) / a0;
            b2 = b0;
            a1 = (-2.0 * cw) / a0;
            a2 = (1.0 - alpha) / a0;
        }

        void set_bandpass(double f0, double fs, double q = 0.85) noexcept {
            const double fc = std::clamp(f0, 50.0, fs * 0.45);
            const double w0 = 2.0 * kPi * fc / fs;
            const double cw = std::cos(w0);
            const double alpha = std::sin(w0) / (2.0 * q);
            const double a0 = 1.0 + alpha;
            b0 = alpha / a0;
            b1 = 0.0;
            b2 = -alpha / a0;
            a1 = (-2.0 * cw) / a0;
            a2 = (1.0 - alpha) / a0;
        }

        void process_stereo(float& l, float& r) noexcept {
            const double xl = static_cast<double>(l);
            const double yl = b0 * xl + z1_l;
            z1_l = b1 * xl - a1 * yl + z2_l;
            z2_l = b2 * xl - a2 * yl;
            l = static_cast<float>(yl);

            const double xr = static_cast<double>(r);
            const double yr = b0 * xr + z1_r;
            z1_r = b1 * xr - a1 * yr + z2_r;
            z2_r = b2 * xr - a2 * yr;
            r = static_cast<float>(yr);
        }

        float process_mono(float x) noexcept {
            const double xd = static_cast<double>(x);
            const double y = b0 * xd + z1_l;
            z1_l = b1 * xd - a1 * y + z2_l;
            z2_l = b2 * xd - a2 * y;
            return static_cast<float>(y);
        }
    };

    struct Lr4ThreeBand {
        Bq lp_lo1, lp_lo2;
        Bq hp_lo1, hp_lo2;
        Bq lp_hi1, lp_hi2;
        Bq hp_hi1, hp_hi2;

        void prepare(double fs) noexcept {
            lp_lo1.set_lowpass(220.0, fs);
            lp_lo2.set_lowpass(220.0, fs);
            hp_lo1.set_highpass(220.0, fs);
            hp_lo2.set_highpass(220.0, fs);
            lp_hi1.set_lowpass(2800.0, fs);
            lp_hi2.set_lowpass(2800.0, fs);
            hp_hi1.set_highpass(2800.0, fs);
            hp_hi2.set_highpass(2800.0, fs);
        }

        void reset() noexcept {
            lp_lo1.reset(); lp_lo2.reset();
            hp_lo1.reset(); hp_lo2.reset();
            lp_hi1.reset(); lp_hi2.reset();
            hp_hi1.reset(); hp_hi2.reset();
        }

        void split(float in_l, float in_r,
                   float& lo_l, float& lo_r,
                   float& mid_l, float& mid_r,
                   float& hi_l, float& hi_r) noexcept {
            lo_l = in_l; lo_r = in_r;
            lp_lo1.process_stereo(lo_l, lo_r);
            lp_lo2.process_stereo(lo_l, lo_r);

            float mh_l = in_l, mh_r = in_r;
            hp_lo1.process_stereo(mh_l, mh_r);
            hp_lo2.process_stereo(mh_l, mh_r);

            mid_l = mh_l; mid_r = mh_r;
            lp_hi1.process_stereo(mid_l, mid_r);
            lp_hi2.process_stereo(mid_l, mid_r);

            hi_l = mh_l; hi_r = mh_r;
            hp_hi1.process_stereo(hi_l, hi_r);
            hp_hi2.process_stereo(hi_l, hi_r);
        }
    };

    // Shared lock-free coordination between Deck A and Deck B audio threads.
    std::atomic<std::uint64_t> overlap_epoch{0};
    std::atomic<std::uint64_t> overlap_start_tick_ms{0};
    std::atomic<bool> dual_active{false};
    std::atomic<float> deck_b_vocal_env{0.0f};
    std::atomic<float> last_vocal_duck_db{0.0f};
    std::atomic<float> last_deck_a_level{0.0f};
    std::atomic<float> last_deck_b_level{0.0f};

    // Deck A exclusive audio-thread state.
    Lr4ThreeBand lr4_a{};
    double fs_a{0.0};
    std::uint64_t epoch_a{0};
    float vocal_duck_gain_a{1.0f};

    // Deck B exclusive audio-thread state.
    Lr4ThreeBand lr4_b{};
    Bq vocal_bp_b{};
    double fs_b{0.0};
    std::uint64_t epoch_b{0};
    float vocal_env_b{0.0f};

    static float compute_bass_swap(float progress) noexcept {
        // Smooth cosine bass-swap around midpoint [0.42..0.54] so Deck A & B kicks never clash.
        const float t = std::clamp((progress - 0.42f) / 0.12f, 0.0f, 1.0f);
        return 0.5f * (1.0f - std::cos(static_cast<float>(kPi) * t));
    }

    void process_deck_a(float* pcm, std::uint32_t frames, double fs, float progress) noexcept {
        if (!pcm || frames == 0u || fs <= 0.0) return;
        const std::uint64_t ep = overlap_epoch.load(std::memory_order_acquire);
        if (std::abs(fs_a - fs) > 1.0) {
            lr4_a.prepare(fs);
            lr4_a.reset();
            fs_a = fs;
            epoch_a = ep;
            vocal_duck_gain_a = 1.0f;
        } else if (epoch_a != ep) {
            lr4_a.reset();
            epoch_a = ep;
            vocal_duck_gain_a = 1.0f;
        }

        const float swap = compute_bass_swap(progress);
        // Smooth equal-power fade-out (1.0 -> 0.0) so Real Song A exits silky-smooth with zero abrupt cut
        // even when Apple Music's native Crossfade setting is OFF!
        const float vol_a = std::cos(0.5f * static_cast<float>(kPi) * std::clamp(progress, 0.0f, 1.0f));
        const float low_gain = (1.0f - swap) * vol_a;
        const float b_vocal = deck_b_vocal_env.load(std::memory_order_relaxed);
        const float vocal_excess = std::clamp((b_vocal - 0.025f) * 9.0f, 0.0f, 1.0f);
        // Up to -10 dB center-channel vocal ducking on Deck A when Deck B's vocalist enters.
        const float target_duck = 1.0f - vocal_excess * 0.684f;
        const float env_coeff = 1.0f - std::exp(-1.0f / static_cast<float>(std::max(500.0, fs * 0.045)));

        float peak_a = 0.0f;
        for (std::uint32_t i = 0; i < frames; ++i) {
            float l = pcm[2 * i];
            float r = pcm[2 * i + 1];
            if (!std::isfinite(l)) l = 0.0f;
            if (!std::isfinite(r)) r = 0.0f;

            float lo_l, lo_r, mid_l, mid_r, hi_l, hi_r;
            lr4_a.split(l, r, lo_l, lo_r, mid_l, mid_r, hi_l, hi_r);

            vocal_duck_gain_a += (target_duck - vocal_duck_gain_a) * env_coeff;
            // Mid-Side vocal-clash ducking on MID band only: duck center M, keep stereo S open!
            const float m = 0.5f * (mid_l + mid_r) * vocal_duck_gain_a * vol_a;
            const float s = 0.5f * (mid_l - mid_r) * vol_a;
            const float out_l = std::clamp(lo_l * low_gain + (m + s) + hi_l * vol_a, -1.0f, 1.0f);
            const float out_r = std::clamp(lo_r * low_gain + (m - s) + hi_r * vol_a, -1.0f, 1.0f);
            pcm[2 * i] = out_l;
            pcm[2 * i + 1] = out_r;
            peak_a = std::max(peak_a, std::max(std::abs(out_l), std::abs(out_r)));
        }

        const float duck_db = 20.0f * std::log10(std::max(0.05f, vocal_duck_gain_a));
        last_vocal_duck_db.store(duck_db, std::memory_order_relaxed);
        last_deck_a_level.store(std::clamp(peak_a, 0.0f, 1.0f), std::memory_order_relaxed);
    }

    void process_deck_b(float* pcm, std::uint32_t frames, double fs, float progress) noexcept {
        if (!pcm || frames == 0u || fs <= 0.0) return;
        const std::uint64_t ep = overlap_epoch.load(std::memory_order_acquire);
        if (std::abs(fs_b - fs) > 1.0) {
            lr4_b.prepare(fs);
            lr4_b.reset();
            vocal_bp_b.set_bandpass(1150.0, fs, 0.75);
            vocal_bp_b.reset();
            fs_b = fs;
            epoch_b = ep;
            vocal_env_b = 0.0f;
        } else if (epoch_b != ep) {
            lr4_b.reset();
            vocal_bp_b.reset();
            epoch_b = ep;
            vocal_env_b = 0.0f;
        }

        const float swap = compute_bass_swap(progress);
        // Smooth equal-power fade-in (0.0 -> 1.0) so Real Song B blooms seamlessly underneath Song A!
        const float vol_b = std::sin(0.5f * static_cast<float>(kPi) * std::clamp(progress, 0.0f, 1.0f));
        const float low_gain = swap * vol_b;
        double vocal_sq = 0.0;
        float peak_b = 0.0f;

        for (std::uint32_t i = 0; i < frames; ++i) {
            float l = pcm[2 * i];
            float r = pcm[2 * i + 1];
            if (!std::isfinite(l)) l = 0.0f;
            if (!std::isfinite(r)) r = 0.0f;

            // Measure Deck B center-channel vocal presence (300..3200 Hz) for Deck A's anti-clash ducking.
            const float center = 0.5f * (l + r);
            const float v = vocal_bp_b.process_mono(center);
            vocal_sq += static_cast<double>(v) * static_cast<double>(v);

            float lo_l, lo_r, mid_l, mid_r, hi_l, hi_r;
            lr4_b.split(l, r, lo_l, lo_r, mid_l, mid_r, hi_l, hi_r);

            const float out_l = std::clamp(lo_l * low_gain + (mid_l + hi_l) * vol_b, -1.0f, 1.0f);
            const float out_r = std::clamp(lo_r * low_gain + (mid_r + hi_r) * vol_b, -1.0f, 1.0f);
            pcm[2 * i] = out_l;
            pcm[2 * i + 1] = out_r;
            peak_b = std::max(peak_b, std::max(std::abs(out_l), std::abs(out_r)));
        }

        const float block_vocal_rms = static_cast<float>(std::sqrt(vocal_sq / static_cast<double>(frames)));
        vocal_env_b = (block_vocal_rms > vocal_env_b)
            ? (vocal_env_b * 0.40f + block_vocal_rms * 0.60f)
            : (vocal_env_b * 0.85f + block_vocal_rms * 0.15f);
        deck_b_vocal_env.store(vocal_env_b, std::memory_order_relaxed);
        last_deck_b_level.store(std::clamp(peak_b, 0.0f, 1.0f), std::memory_order_relaxed);
    }
};

using betteram::core::PreArmSincDeglitcher;

// Zero-allocation real-time 2048-pt radix-2 FFT 32-band log spectrum (23.4 Hz bin resolution
// with fractional sub-bass interpolation and perceptual pink-noise tilt), 64-sample waveform
// scope, and <160 Hz bass-onset beat pulse analyzer for SHM v11 Cinema Visualizer.
struct RealtimeVisualizerAnalyzer {
    static constexpr std::size_t kFftSize = 2048u;
    static constexpr std::size_t kSpecBands = 32u;
    static constexpr std::size_t kScopeSamples = 64u;

    std::array<float, kFftSize> mono_ring{};
    std::array<float, kFftSize> hann_win{};
    std::array<float, kFftSize> fft_re{};
    std::array<float, kFftSize> fft_im{};
    std::array<float, kSpecBands> smooth_spec32{};
    std::array<double, kSpecBands + 1u> band_edges_hz{};
    std::size_t ring_write{0};
    float bass_avg{0.02f};
    float beat_pulse{0.0f};
    bool initialized{false};

    void ensure_initialized() noexcept {
        if (initialized) return;
        for (std::size_t i = 0; i < kFftSize; ++i) {
            const double phase = (2.0 * kPi * static_cast<double>(i)) / static_cast<double>(kFftSize - 1u);
            hann_win[i] = static_cast<float>(0.5 * (1.0 - std::cos(phase)));
        }
        // 32 log-spaced frequency bands from 28 Hz to 16 kHz.
        constexpr double f_min = 28.0;
        constexpr double f_max = 16000.0;
        const double ratio = f_max / f_min;
        for (std::size_t i = 0; i <= kSpecBands; ++i) {
            const double t = static_cast<double>(i) / static_cast<double>(kSpecBands);
            band_edges_hz[i] = f_min * std::pow(ratio, t);
        }
        initialized = true;
    }

    static void fft_radix2(std::array<float, kFftSize>& re, std::array<float, kFftSize>& im) noexcept {
        // Bit-reversal permutation.
        for (std::size_t i = 1, j = 0; i < kFftSize; ++i) {
            std::size_t bit = kFftSize >> 1u;
            for (; (j & bit) != 0u; bit >>= 1u) {
                j ^= bit;
            }
            j ^= bit;
            if (i < j) {
                std::swap(re[i], re[j]);
                std::swap(im[i], im[j]);
            }
        }
        // Iterative Cooley-Tukey butterflies.
        for (std::size_t len = 2u; len <= kFftSize; len <<= 1u) {
            const std::size_t half = len >> 1u;
            const double ang = -2.0 * kPi / static_cast<double>(len);
            const float wlen_re = static_cast<float>(std::cos(ang));
            const float wlen_im = static_cast<float>(std::sin(ang));
            for (std::size_t i = 0u; i < kFftSize; i += len) {
                float w_re = 1.0f;
                float w_im = 0.0f;
                for (std::size_t j = 0u; j < half; ++j) {
                    const std::size_t u = i + j;
                    const std::size_t v = u + half;
                    const float vr = re[v] * w_re - im[v] * w_im;
                    const float vi = re[v] * w_im + im[v] * w_re;
                    re[v] = re[u] - vr;
                    im[v] = im[u] - vi;
                    re[u] += vr;
                    im[u] += vi;
                    const float next_w_re = w_re * wlen_re - w_im * wlen_im;
                    const float next_w_im = w_re * wlen_im + w_im * wlen_re;
                    w_re = next_w_re;
                    w_im = next_w_im;
                }
            }
        }
    }

    void process_interleaved(
        const float* pcm,
        std::uint32_t frames,
        std::uint32_t channels,
        double fs,
        AudioTelemetryShm* shm) noexcept {
        if (!pcm || frames == 0u || channels == 0u || fs <= 0.0 || !shm) return;
        ensure_initialized();

        auto read_mono = [pcm, channels](std::uint32_t frame_idx) noexcept -> float {
            const std::size_t base = static_cast<std::size_t>(frame_idx) * static_cast<std::size_t>(channels);
            if (channels == 1u) {
                const float v = pcm[base];
                return std::isfinite(v) ? v : 0.0f;
            }
            const float l = pcm[base];
            const float r = pcm[base + 1u];
            const float m = 0.5f * ((std::isfinite(l) ? l : 0.0f) + (std::isfinite(r) ? r : 0.0f));
            return m;
        };

        // 1. 64-sample decimated waveform scope [-1..1].
        for (std::size_t s = 0; s < kScopeSamples; ++s) {
            const std::uint32_t idx = (frames > 1u)
                ? static_cast<std::uint32_t>((s * static_cast<std::size_t>(frames - 1u)) / (kScopeSamples - 1u))
                : 0u;
            const float sample = std::clamp(read_mono(idx), -1.0f, 1.0f);
            shm->scope_64[s].store(sample, std::memory_order_relaxed);
        }

        // 2. Append strided mono audio into 2048-sample circular FFT window (keeps fs_eff near 44.1-48 kHz).
        const std::uint32_t stride = (fs >= 176000.0) ? 4u : (fs >= 88000.0) ? 2u : 1u;
        const double fs_eff = fs / static_cast<double>(stride);
        for (std::uint32_t i = 0; i < frames; i += stride) {
            mono_ring[ring_write] = read_mono(i);
            ring_write = (ring_write + 1u) & (kFftSize - 1u);
        }

        // 3. Apply Hann window & run zero-alloc 2048-pt FFT.
        for (std::size_t i = 0; i < kFftSize; ++i) {
            const std::size_t src = (ring_write + i) & (kFftSize - 1u);
            fft_re[i] = mono_ring[src] * hann_win[i];
            fft_im[i] = 0.0f;
        }
        fft_radix2(fft_re, fft_im);

        const double bin_hz = fs_eff / static_cast<double>(kFftSize);
        const double inv_fft = 2.0 / static_cast<double>(kFftSize);
        const std::size_t max_bin = (kFftSize / 2u) - 1u;
        auto bin_mag = [&](std::size_t k) noexcept -> double {
            const double re = static_cast<double>(fft_re[k]);
            const double im = static_cast<double>(fft_im[k]);
            return std::sqrt(re * re + im * im) * inv_fft;
        };

        // 4. Aggregate into 32 logarithmic spectrum bands [0..1] with fractional bin interpolation
        //    on narrow sub-bass bands (eliminating flat stair-steps) and pink-noise perceptual tilt.
        for (std::size_t b = 0; b < kSpecBands; ++b) {
            const double f_lo = band_edges_hz[b];
            const double f_hi = band_edges_hz[b + 1u];
            if (f_lo >= fs_eff * 0.48) {
                smooth_spec32[b] *= 0.84f;
                shm->spectrum_32[b].store(smooth_spec32[b], std::memory_order_relaxed);
                continue;
            }
            const double exact_lo = f_lo / bin_hz;
            const double exact_hi = f_hi / bin_hz;
            double band_mag = 0.0;
            if (exact_hi - exact_lo < 1.25) {
                const double exact_mid = std::clamp(std::sqrt(exact_lo * exact_hi), 1.0, static_cast<double>(max_bin));
                const std::size_t k0 = std::clamp<std::size_t>(static_cast<std::size_t>(std::floor(exact_mid)), 1u, max_bin);
                const std::size_t k1 = std::min<std::size_t>(k0 + 1u, max_bin);
                const double frac = exact_mid - static_cast<double>(k0);
                band_mag = bin_mag(k0) * (1.0 - frac) + bin_mag(k1) * frac;
            } else {
                const std::size_t k_lo = std::clamp<std::size_t>(
                    static_cast<std::size_t>(std::floor(exact_lo)), 1u, max_bin);
                const std::size_t k_hi = std::clamp<std::size_t>(
                    std::max<std::size_t>(k_lo, static_cast<std::size_t>(std::ceil(exact_hi))), 1u, max_bin);
                double sum_sq = 0.0;
                double peak_mag = 0.0;
                for (std::size_t k = k_lo; k <= k_hi; ++k) {
                    const double m = bin_mag(k);
                    sum_sq += m * m;
                    if (m > peak_mag) peak_mag = m;
                }
                const double rms_mag = std::sqrt(sum_sq / static_cast<double>(k_hi - k_lo + 1u));
                band_mag = 0.65 * peak_mag + 0.35 * rms_mag;
            }
            // Perceptual pink-noise tilt (+0 dB at 28 Hz -> +15 dB at 16 kHz) so treble dances cleanly.
            const double tilt_db = 15.0 * (static_cast<double>(b) / static_cast<double>(kSpecBands - 1u));
            const double db = 20.0 * std::log10(std::max(1e-5, band_mag * 2.4)) + tilt_db;
            const float norm = static_cast<float>(std::clamp((db + 56.0) / 56.0, 0.0, 1.0));
            const float prev = smooth_spec32[b];
            smooth_spec32[b] = (norm > prev)
                ? (prev * 0.28f + norm * 0.72f)
                : (prev * 0.82f + norm * 0.18f);
            shm->spectrum_32[b].store(smooth_spec32[b], std::memory_order_relaxed);
        }

        // 5. Bass onset detector (< 160 Hz energy jump) -> beat_pulse [0..1].
        const std::size_t bass_hi_bin = std::clamp<std::size_t>(
            static_cast<std::size_t>(std::ceil(160.0 / bin_hz)), 2u, max_bin);
        double bass_sum = 0.0;
        for (std::size_t k = 1u; k <= bass_hi_bin; ++k) {
            bass_sum += bin_mag(k);
        }
        const float bass_energy = static_cast<float>(bass_sum / static_cast<double>(bass_hi_bin));
        const float excess = std::max(0.0f, bass_energy - bass_avg * 1.15f);
        bass_avg = bass_avg * 0.92f + bass_energy * 0.08f;
        const float onset = std::clamp(excess * 7.5f + std::clamp(bass_energy * 1.4f, 0.0f, 0.35f), 0.0f, 1.0f);
        if (onset > beat_pulse) {
            beat_pulse = beat_pulse * 0.25f + onset * 0.75f;
        } else {
            beat_pulse *= 0.86f;
        }
        shm->beat_pulse.store(std::clamp(beat_pulse, 0.0f, 1.0f), std::memory_order_relaxed);
    }
};

// Zero-repetition diffused ambient wash bridge for AVCFPlayerSetRate transitions
// (Slowed + Reverb, Nightcore, Vaporwave, 0.90x..1.25x).
// CoreMedia flushes its internal audio queue to 0.000 for ~120-250 ms whenever playback
// rate changes. Instead of looping dry audio (which repeats the active syllable/beat like
// a stutter), this zero-allocation stereo Schroeder diffuser + 1.8 kHz warm low-pass lets
// only a silky, non-repeating ambient harmonic tail breathe softly across the flush gap,
// then raised-cosine crossfades cleanly into the live new-rate stream!
struct RateChangeContinuityBridge {
    static constexpr std::size_t kMaxCombLen = 16384u; // supports up to 384 kHz (~42 ms)
    static constexpr std::size_t kMaxApLen = 4096u;    // supports up to 384 kHz (~10.6 ms)

    struct Comb {
        std::vector<float> buf;
        std::size_t len{1024u};
        std::size_t pos{0u};
        float lp{0.0f};
        Comb() : buf(kMaxCombLen, 0.0f) {}
        void reset() noexcept {
            std::fill(buf.begin(), buf.end(), 0.0f);
            pos = 0u;
            lp = 0.0f;
        }
        float process(float in, float fb, float damp) noexcept {
            const float y = buf[pos];
            lp = y * (1.0f - damp) + lp * damp;
            buf[pos] = in + lp * fb;
            if (++pos >= len) pos = 0u;
            return y;
        }
    };

    struct Allpass {
        std::vector<float> buf;
        std::size_t len{256u};
        std::size_t pos{0u};
        Allpass() : buf(kMaxApLen, 0.0f) {}
        void reset() noexcept {
            std::fill(buf.begin(), buf.end(), 0.0f);
            pos = 0u;
        }
        float process(float in, float g = 0.5f) noexcept {
            const float d = buf[pos];
            const float v = in + d * g;
            buf[pos] = v;
            if (++pos >= len) pos = 0u;
            return d - v * g;
        }
    };

    std::array<Comb, 4> comb_l{};
    std::array<Comb, 4> comb_r{};
    std::array<Allpass, 2> ap_l{};
    std::array<Allpass, 2> ap_r{};
    std::uint32_t configured_sr{0u};
    float in_lp_l{0.0f};
    float in_lp_r{0.0f};
    float in_lp_coeff{0.15f};
    bool has_warm_signal{false};

    std::atomic<std::uint64_t> armed_until_tick_ms{0u};
    bool bridging{false};
    bool exiting_xfade{false};
    std::size_t bridge_samples_emitted{0u};
    std::size_t exit_pos{0u};
    std::size_t exit_len{0u};
    float tail_decay_env{1.0f};

    void configure_for_sr(std::uint32_t sample_rate_hz) noexcept {
        const std::uint32_t sr = std::clamp<std::uint32_t>(sample_rate_hz, 8000u, 384000u);
        if (sr == configured_sr) return;
        configured_sr = sr;
        // Mutually prime comb & allpass lengths (ms) slightly offset L vs R for wide stereo bloom.
        static constexpr std::array<double, 4> kCombMsL = {19.3, 24.1, 29.7, 35.3};
        static constexpr std::array<double, 4> kCombMsR = {20.1, 25.3, 31.1, 36.7};
        static constexpr std::array<double, 2> kApMsL = {4.7, 6.9};
        static constexpr std::array<double, 2> kApMsR = {5.3, 7.4};
        for (std::size_t i = 0; i < 4u; ++i) {
            comb_l[i].len = std::clamp<std::size_t>(
                static_cast<std::size_t>(kCombMsL[i] * 0.001 * static_cast<double>(sr)), 64u, kMaxCombLen - 1u);
            comb_r[i].len = std::clamp<std::size_t>(
                static_cast<std::size_t>(kCombMsR[i] * 0.001 * static_cast<double>(sr)), 64u, kMaxCombLen - 1u);
            comb_l[i].pos %= comb_l[i].len;
            comb_r[i].pos %= comb_r[i].len;
        }
        for (std::size_t i = 0; i < 2u; ++i) {
            ap_l[i].len = std::clamp<std::size_t>(
                static_cast<std::size_t>(kApMsL[i] * 0.001 * static_cast<double>(sr)), 32u, kMaxApLen - 1u);
            ap_r[i].len = std::clamp<std::size_t>(
                static_cast<std::size_t>(kApMsR[i] * 0.001 * static_cast<double>(sr)), 32u, kMaxApLen - 1u);
            ap_l[i].pos %= ap_l[i].len;
            ap_r[i].pos %= ap_r[i].len;
        }
        // ~1.8 kHz 1-pole low-pass so vocal consonants & hi-hats melt cleanly into a silky pad
        const double fc = 1800.0;
        const double x = std::exp(-2.0 * kPi * fc / static_cast<double>(sr));
        in_lp_coeff = static_cast<float>(std::clamp(1.0 - x, 0.01, 0.99));
    }

    void arm(std::uint64_t now_ms, std::uint64_t window_ms = 650u) noexcept {
        armed_until_tick_ms.store(now_ms + window_ms, std::memory_order_release);
    }

    [[nodiscard]] bool is_armed_or_active(std::uint64_t now_ms) const noexcept {
        if (bridging || exiting_xfade) return true;
        const std::uint64_t until = armed_until_tick_ms.load(std::memory_order_acquire);
        return (until > 0u && now_ms <= until);
    }

    void reset_rt() noexcept {
        bridging = false;
        exiting_xfade = false;
        has_warm_signal = false;
        in_lp_l = 0.0f;
        in_lp_r = 0.0f;
        tail_decay_env = 1.0f;
        for (auto& c : comb_l) c.reset();
        for (auto& c : comb_r) c.reset();
        for (auto& a : ap_l) a.reset();
        for (auto& a : ap_r) a.reset();
    }

    void tick_diffuser(float in_l, float in_r, float fb, float damp, float& out_l, float& out_r) noexcept {
        in_lp_l += in_lp_coeff * (in_l - in_lp_l);
        in_lp_r += in_lp_coeff * (in_r - in_lp_r);
        const float feed_l = in_lp_l * 0.32f;
        const float feed_r = in_lp_r * 0.32f;
        float sl = 0.0f;
        float sr = 0.0f;
        for (std::size_t i = 0; i < 4u; ++i) {
            sl += comb_l[i].process(feed_l, fb, damp);
            sr += comb_r[i].process(feed_r, fb, damp);
        }
        sl *= 0.28f;
        sr *= 0.28f;
        for (std::size_t i = 0; i < 2u; ++i) {
            sl = ap_l[i].process(sl, 0.48f);
            sr = ap_r[i].process(sr, 0.48f);
        }
        out_l = sl;
        out_r = sr;
    }

    void prime_live(const float* pcm, std::size_t frames) noexcept {
        float dl = 0.0f, dr = 0.0f;
        // Moderate feedback (0.72) while priming keeps tail warm and lush without ever building up
        for (std::size_t i = 0u; i < frames; ++i) {
            tick_diffuser(pcm[2u * i], pcm[2u * i + 1u], 0.72f, 0.42f, dl, dr);
        }
        has_warm_signal = true;
    }

    // Returns true if pcm was synthesized/modified by the bridge (caller should clear SILENT flag).
    bool process_stereo_f32(
        float* pcm,
        std::size_t frames,
        std::uint32_t sample_rate_hz,
        std::uint64_t now_ms,
        bool input_silent,
        float input_peak) noexcept {
        configure_for_sr(sample_rate_hz);
        const std::uint64_t until = armed_until_tick_ms.load(std::memory_order_acquire);
        const bool armed = (until > 0u && now_ms <= until);
        const bool hole_now = input_silent || (input_peak < 0.002f);

        if (!armed && !bridging && !exiting_xfade) {
            if (!hole_now) {
                prime_live(pcm, frames);
            }
            return false;
        }

        const std::size_t sr = std::clamp<std::size_t>(sample_rate_hz, 8000u, 384000u);
        const std::size_t entry_fade = std::max<std::size_t>(64u, sr / 160u); // ~6 ms soft attack
        const float per_sample_decay = std::exp(-1.0f / (0.18f * static_cast<float>(sr))); // 180 ms natural decay

        if (armed && hole_now) {
            if (!bridging) {
                if (!has_warm_signal) {
                    return false;
                }
                bridge_samples_emitted = 0u;
                tail_decay_env = 1.0f;
                bridging = true;
                exiting_xfade = false;
            }

            // Emit pure diffused ambient reverb tail decaying smoothly (ZERO beat/syllable repetition!)
            for (std::size_t i = 0u; i < frames; ++i) {
                float bl = 0.0f, br = 0.0f;
                tick_diffuser(0.0f, 0.0f, 0.80f, 0.48f, bl, br);
                float env = tail_decay_env * 0.72f;
                if (bridge_samples_emitted < entry_fade) {
                    const float t = static_cast<float>(bridge_samples_emitted) / static_cast<float>(entry_fade);
                    env *= 0.5f * (1.0f - std::cos(static_cast<float>(kPi) * t));
                }
                pcm[2u * i] = std::clamp(bl * env, -0.92f, 0.92f);
                pcm[2u * i + 1u] = std::clamp(br * env, -0.92f, 0.92f);
                tail_decay_env *= per_sample_decay;
                ++bridge_samples_emitted;
            }
            return true;
        }

        // Live new-rate audio is present again!
        if (bridging) {
            bridging = false;
            exiting_xfade = true;
            exit_pos = 0u;
            exit_len = std::max<std::size_t>(128u, sr / 30u); // ~33 ms silky raised-cosine blend back in
            armed_until_tick_ms.store(0u, std::memory_order_release);
        }

        if (exiting_xfade) {
            for (std::size_t i = 0u; i < frames; ++i) {
                if (exit_pos < exit_len) {
                    float bl = 0.0f, br = 0.0f;
                    tick_diffuser(pcm[2u * i], pcm[2u * i + 1u], 0.74f, 0.44f, bl, br);
                    const float t = static_cast<float>(exit_pos) / static_cast<float>(exit_len);
                    const float w = 0.5f * (1.0f - std::cos(static_cast<float>(kPi) * t));
                    const float tail_gain = tail_decay_env * 0.72f * (1.0f - w);
                    pcm[2u * i] = std::clamp(bl * tail_gain + pcm[2u * i] * w, -0.98f, 0.98f);
                    pcm[2u * i + 1u] = std::clamp(br * tail_gain + pcm[2u * i + 1u] * w, -0.98f, 0.98f);
                    tail_decay_env *= per_sample_decay;
                    ++exit_pos;
                } else {
                    exiting_xfade = false;
                    // Keep priming remaining frames cleanly
                    if (i < frames && !hole_now) {
                        prime_live(pcm + 2u * i, frames - i);
                    }
                    break;
                }
            }
            return true;
        }

        if (!hole_now) {
            prime_live(pcm, frames);
        }
        return false;
    }
};

// Global audio hook state (lives inside AMPLibraryAgent.exe).
struct GlobalAudioEngineState {
    std::mutex map_mu;   // Used ONLY off the audio thread (Initialize / GetService / Stop / Reset)
    std::mutex diag_mu;  // Used ONLY off the audio thread (never inside GetBuffer / ReleaseBuffer)
    std::filesystem::path diag_log_path;
    std::unordered_map<void*, StreamMeta> client_formats;
    std::array<TrackedRenderStream, kMaxTrackedStreams> tracked_streams{};
    StreamMeta default_stream_meta{};

    // Deferred dual-stream diagnostic events logged on the 40 ms worker (zero disk I/O on audio thread!)
    std::atomic<bool> diag_dual_begin_pending{false};
    std::atomic<std::uint32_t> diag_dual_begin_active{0};
    std::atomic<void*> diag_dual_begin_a{nullptr};
    std::atomic<void*> diag_dual_begin_b{nullptr};
    std::atomic<bool> diag_dual_end_pending{false};
    std::atomic<std::uint32_t> diag_dual_end_active{0};
    std::atomic<std::uint64_t> diag_dual_end_ms{0};

    betteram::core::RealTimeDspGraph dsp;
    betteram::core::RealTimeDspGraph dsp_deck_b; // Dedicated EQ/Limiter instance for concurrent Deck B WASAPI stream
    betteram::core::PlaybackEffectsRack fx_rack;
    betteram::core::PlaybackEffectsRack fx_rack_deck_b;
    std::atomic<std::uint64_t> active_effects_mask{0ULL};
    std::atomic<std::uint64_t> fx_tail_until_tick_ms{0ULL};
    std::uint64_t last_synced_effects_mask{UINT64_MAX};
    bool last_synced_sing_karaoke{false};
    bool last_synced_sing_isolate{false};
    bool last_synced_atmos_leveler{false};
    float last_synced_sing_vocal_level{-1.0f};
    betteram::core::DjAutomixProcessor dj_automix;
    DualStreamMixDsp dual_stream_dsp;
    PreArmSincDeglitcher prearm_deglitcher;
    bool deglitcher_was_active{false};
    RateChangeContinuityBridge rate_bridge;
    RealtimeVisualizerAnalyzer vis_analyzer;
    betteram::core::MixtapeRecorder mixtape_recorder;
    bool mixtape_last_requested{false};
    betteram::core::NeuralSingStream neural_sing;
    betteram::win::KaraokeMicStudio mic_studio;
    betteram::win::SingModelManager sing_model_inspector;
    std::uint64_t last_sing_control_poll_ms{0};
    std::uint64_t last_sing_model_inspect_ms{0};
    std::atomic<std::uint8_t> loaded_sing_model_mode{0};
    std::atomic<std::uint8_t> loading_sing_model_mode{0};
    std::atomic<bool> sing_model_load_in_flight{false};
    std::atomic<bool> sing_model_load_failed{false};
    std::uint8_t last_attempted_sing_mode{0};
    std::thread sing_loader_thread;
    bool last_voc_ft_ready{false};
    bool last_inst_hq_ready{false};
    betteram::win::KaraokeMicConfig last_synced_mic_cfg{};
    std::uint64_t neural_sing_tail_until_tick_ms{0};
    bool neural_sing_was_active{false};
    std::atomic<std::uint64_t> next_stream_seq{1};
    std::atomic<bool> pending_dj_cancel{false};
    std::atomic<bool> native_overlap_active{false};
    std::atomic<bool> isolated_taps_handling_overlap{false};
    std::atomic<std::uint64_t> prearm_deglitch_until_tick_ms{0};
    std::atomic<float> native_overlap_progress{0.0f};
    std::uint64_t last_logged_deglitch_repairs{0};
    std::atomic<double> prepared_rate_hz{0.0};
    std::atomic<double> prepared_rate_hz_b{0.0};
    std::atomic<bool> dsp_bypass{true};
    std::atomic<bool> hook_active{false};
    std::atomic<void*> active_started_client{nullptr};
    std::uint64_t last_seen_control_gen{0};
    std::uint64_t last_automix_prebloom_gen{0};
    std::uint64_t last_automix_trigger_gen{0};
    std::uint64_t last_automix_track_b_gen{0};
    std::uint64_t last_hint_gen{0};
    std::uint64_t last_avcf_plan_gen{0};
    std::uint64_t last_avcf_mix_now_gen{0};
    std::uint64_t last_avcf_hook_events{0};
    std::uint64_t last_up_next_poll_ms{0};
    std::uint64_t last_clock_poll_ms{0};
    std::uint32_t last_seen_action_seq{0};
    std::uint64_t last_enforced_wasapi_init_gen{0};
    std::uint64_t pending_volume_reassert_at_ms{0};
    // Point B Dual-Point Silent-Start Oracle telemetry (lock-free from WASAPI audio thread)
    std::atomic<std::uint64_t> last_nonzero_wasapi_pcm_tick_ms{0u};
    std::atomic<std::uint64_t> last_silent_wasapi_flag_tick_ms{0u};
    betteram::core::SilentStartOracle silent_start_oracle;
    float cached_avcf_rate{1.0f};
    bool meta_a_populated{false};
    bool meta_b_populated{false};
    std::uint32_t last_applied_avcf_style{0xFFFFFFFFu};
    bool last_applied_avcf_enabled{false};
    float pending_overlap_tempo_ratio{1.0f};
    float pending_retry_advance_sec{0.0f};
    float pending_cue_in_sec{0.0f};
    bool pending_retry_force_reapply{false};
    bool has_pending_overlap_retry{false};
    bool avcf_rate_modified{false};
    std::string last_applied_signature;
    AudioTelemetryShmHandle shm;

    // Smoothed 10-band live spectrum & click-free AutoMix/Sleep fade gain (audio-thread only, zero allocs).
    std::array<float, kEqBandCount> smooth_bands{};
    float current_fade_gain{1.0f};
    float current_fade_gain_b{1.0f};
    std::array<float, 2048> scratch_stereo{};   // For 16-bit PCM fallback without heap allocs (Deck A / single stream).
    std::array<float, 2048> scratch_stereo_b{}; // Dedicated 16-bit scratch for concurrent Deck B stream.
    std::array<float, 2048> scratch_mc_lr{};    // Zero-alloc multichannel L/R scratch for NeuralSingStream.

    // Saved original COM vtable entries + addresses for clean uninstall.
    void** client_vtbl{nullptr};
    void** render_vtbl{nullptr};
    using InitializeFn = HRESULT(STDMETHODCALLTYPE*)(
        IAudioClient*, AUDCLNT_SHAREMODE, DWORD, REFERENCE_TIME, REFERENCE_TIME, const WAVEFORMATEX*, LPCGUID);
    using SimpleClientFn = HRESULT(STDMETHODCALLTYPE*)(IAudioClient*);
    using GetServiceFn = HRESULT(STDMETHODCALLTYPE*)(IAudioClient*, REFIID, void**);
    using GetBufferFn = HRESULT(STDMETHODCALLTYPE*)(IAudioRenderClient*, UINT32, BYTE**);
    using ReleaseBufferFn = HRESULT(STDMETHODCALLTYPE*)(IAudioRenderClient*, UINT32, DWORD);

    InitializeFn orig_initialize{nullptr};
    SimpleClientFn orig_start{nullptr};
    SimpleClientFn orig_stop{nullptr};
    SimpleClientFn orig_reset{nullptr};
    GetServiceFn orig_get_service{nullptr};
    GetBufferFn orig_get_buffer{nullptr};
    ReleaseBufferFn orig_release_buffer{nullptr};
};

// Lazy immortal singleton: avoids spawning threads during DllMain(DLL_PROCESS_ATTACH)
// and prevents std::thread::join() / DirectML COM teardown under the Windows loader lock
// during ExitProcess(DLL_PROCESS_DETACH), eliminating AMPLibraryAgent 0xc0000409 exit crashes.
GlobalAudioEngineState& get_global_audio_state() {
    static GlobalAudioEngineState* instance = new GlobalAudioEngineState();
    return *instance;
}
#define g_audio (get_global_audio_state())

void log_wasapi_diag(const std::string& line) {
    if (g_audio.diag_log_path.empty()) return;
    std::scoped_lock lk(g_audio.diag_mu);
    std::ofstream ofs(g_audio.diag_log_path, std::ios::app);
    ofs << "[" << GetTickCount64() << "ms] " << line << "\n";
}

bool patch_vtable_slot(void** vtbl, std::size_t idx, void* replacement, void** original_out) {
    if (!vtbl) return false;
    DWORD old_prot = 0;
    if (!VirtualProtect(&vtbl[idx], sizeof(void*), PAGE_EXECUTE_READWRITE, &old_prot)) {
        return false;
    }
    void* prev = InterlockedExchangePointer(&vtbl[idx], replacement);
    if (original_out) *original_out = prev;
    DWORD ignored = 0;
    VirtualProtect(&vtbl[idx], sizeof(void*), old_prot, &ignored);
    return true;
}

StreamMeta parse_waveformat(const WAVEFORMATEX* fmt) {
    StreamMeta m{};
    if (!fmt) return m;
    m.sample_rate_hz = fmt->nSamplesPerSec ? fmt->nSamplesPerSec : 48000u;
    m.channels = fmt->nChannels ? fmt->nChannels : 2u;
    m.bit_depth = fmt->wBitsPerSample ? fmt->wBitsPerSample : 32u;
    if (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        m.is_ieee_float = true;
    } else if (fmt->wFormatTag == WAVE_FORMAT_PCM) {
        m.is_ieee_float = false;
    } else if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && fmt->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
        m.is_ieee_float = (ext->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != 0;
        if (ext->Samples.wValidBitsPerSample > 0) {
            m.bit_depth = ext->Samples.wValidBitsPerSample;
        }
    }
    return m;
}

// Fast zero-allocation Goertzel magnitude estimate for 10 octave bands on mono mix of stereo float buffer.
void update_10band_spectrum(const float* lr, std::uint32_t frames, double fs) noexcept {
    if (!lr || frames < 16 || fs <= 0.0) return;
    // Stride cleanly on 96/192 kHz streams so 256 samples span ~5 ms while keeping Nyquist > 19 kHz (< 6 us!).
    const std::uint32_t max_stride = static_cast<std::uint32_t>(std::max(1.0, std::floor(fs / 38000.0)));
    const std::uint32_t stride = std::clamp<std::uint32_t>(frames / 256u, 1u, max_stride);
    const double fs_eff = fs / static_cast<double>(stride);
    const std::uint32_t n = std::min<std::uint32_t>(frames / stride, 256u);
    if (n < 16u) return;
    const double inv_n = 1.0 / static_cast<double>(n);

    for (std::size_t b = 0; b < kEqBandCount; ++b) {
        const double f = kStandardEqFreqsHz[b];
        if (f >= fs_eff * 0.45) {
            g_audio.smooth_bands[b] *= 0.85f;
            continue;
        }
        const double w = 2.0 * kPi * f / fs_eff;
        const double coeff = 2.0 * std::cos(w);
        double s0 = 0.0, s1 = 0.0, s2 = 0.0;
        for (std::uint32_t i = 0; i < n; ++i) {
            const std::uint32_t idx = i * stride;
            const double x = 0.5 * (static_cast<double>(lr[2u * idx]) + static_cast<double>(lr[2u * idx + 1u]));
            s0 = x + coeff * s1 - s2;
            s2 = s1;
            s1 = s0;
        }
        const double power = std::max(0.0, s1 * s1 + s2 * s2 - coeff * s1 * s2);
        const double mag = std::sqrt(power) * inv_n * 2.4;
        // Convert to perceptual dB-like visual scale [0..1] (-54 dB floor -> 0 dB ceiling)
        const double db = 20.0 * std::log10(std::max(1e-5, mag));
        const float norm = static_cast<float>(std::clamp((db + 54.0) / 54.0, 0.0, 1.0));
        // Fast attack, smooth release for clean visual bounce
        const float prev = g_audio.smooth_bands[b];
        g_audio.smooth_bands[b] = (norm > prev) ? (prev * 0.35f + norm * 0.65f) : (prev * 0.82f + norm * 0.18f);
    }
}

TrackedRenderStream* find_tracked_stream_lockfree(void* render_ptr) noexcept {
    for (auto& slot : g_audio.tracked_streams) {
        if (slot.render_ptr.load(std::memory_order_acquire) == render_ptr) {
            return &slot;
        }
    }
    return nullptr;
}

// Lock-free atomic snapshot of SHM v10 Sing Karaoke / Vocal Isolate / Atmos Leveler controls.
betteram::core::PlaybackEffectsConfig read_shm_effects_config_lockfree(const AudioTelemetryShm* shm) noexcept {
    betteram::core::PlaybackEffectsConfig cfg{};
    if (!shm) return cfg;
    cfg.sing_karaoke_enabled = (shm->sing_karaoke_enabled.load(std::memory_order_acquire) != 0u);
    const float raw_level = shm->sing_vocal_level.load(std::memory_order_acquire);
    cfg.sing_vocal_level = std::isfinite(raw_level) ? std::clamp(raw_level, 0.0f, 1.0f) : 0.15f;
    cfg.sing_vocal_isolate = (shm->sing_vocal_isolate.load(std::memory_order_acquire) != 0u);
    cfg.atmos_leveler_enabled = (shm->atmos_leveler_enabled.load(std::memory_order_acquire) != 0u);
    return cfg;
}

struct LiveSingRouting {
    betteram::core::NeuralSingParams params{};
    bool use_neural_sing{false};
    bool bypass_legacy_fx_sing{false};
    bool mic_enabled{false};
};

// Lock-free atomic snapshot of SHM v12 BetterAM Sing Pro (Neural GPU + Pitch + Live Mic) routing.
LiveSingRouting read_shm_sing_routing_lockfree(const AudioTelemetryShm* shm) noexcept {
    LiveSingRouting out{};
    if (!shm) return out;

    const bool karaoke_on = (shm->sing_karaoke_enabled.load(std::memory_order_acquire) != 0u);
    const bool isolate_on = (shm->sing_vocal_isolate.load(std::memory_order_acquire) != 0u);
    const bool sing_on = karaoke_on || isolate_on;

    const std::uint8_t mode_u8 = shm->sing_engine_mode.load(std::memory_order_acquire);
    const auto mode = (mode_u8 == 1u) ? betteram::core::SingEngineMode::NeuralVocFt
                    : (mode_u8 == 2u) ? betteram::core::SingEngineMode::NeuralInstHq
                                      : betteram::core::SingEngineMode::InstantDsp;

    const float raw_vocal = shm->sing_vocal_level.load(std::memory_order_acquire);
    const float raw_inst = shm->sing_inst_level.load(std::memory_order_acquire);
    float vocal_gain = std::isfinite(raw_vocal) ? std::clamp(raw_vocal, 0.0f, 1.5f) : 0.15f;
    float inst_gain = std::isfinite(raw_inst) ? std::clamp(raw_inst, 0.0f, 1.5f) : 1.0f;
    if (isolate_on && !karaoke_on) {
        inst_gain = 0.0f;
    }

    const int pitch_st = std::clamp<int>(
        static_cast<int>(shm->sing_pitch_semitones.load(std::memory_order_acquire)), -6, 6);

    out.params.enabled = sing_on;
    out.params.mode = mode;
    out.params.vocal_gain = vocal_gain;
    out.params.inst_gain = inst_gain;
    out.params.pitch_semitones = pitch_st;
    out.mic_enabled = (shm->sing_mic_enabled.load(std::memory_order_acquire) != 0u);

    const bool needs_neural_or_pro =
        (sing_on && mode != betteram::core::SingEngineMode::InstantDsp) ||
        (pitch_st != 0) ||
        (sing_on && (std::abs(inst_gain - 1.0f) > 0.005f || vocal_gain > 1.005f));

    out.use_neural_sing = needs_neural_or_pro;
    out.bypass_legacy_fx_sing = sing_on && needs_neural_or_pro;
    return out;
}

// Registers or updates a tracked render stream off the audio thread (holds map_mu).
std::size_t register_tracked_stream(void* client_ptr, void* render_ptr, const StreamMeta& meta) {
    std::scoped_lock lk(g_audio.map_mu);
    TrackedRenderStream* target = nullptr;
    TrackedRenderStream* empty_slot = nullptr;
    TrackedRenderStream* recycle_slot = nullptr;
    std::uint64_t oldest_inactive_seq = UINT64_MAX;
    std::uint64_t oldest_any_seq = UINT64_MAX;
    TrackedRenderStream* oldest_any = nullptr;

    for (auto& slot : g_audio.tracked_streams) {
        void* rp = slot.render_ptr.load(std::memory_order_acquire);
        if (rp == render_ptr) {
            target = &slot;
            break;
        }
        if (rp == nullptr && !empty_slot) {
            empty_slot = &slot;
        } else if (rp != nullptr) {
            const std::uint64_t seq = slot.stream_seq.load(std::memory_order_relaxed);
            if (seq < oldest_any_seq) {
                oldest_any_seq = seq;
                oldest_any = &slot;
            }
            if ((slot.stopped.load(std::memory_order_relaxed) ||
                 slot.last_active_tick_ms.load(std::memory_order_relaxed) == 0u) &&
                seq < oldest_inactive_seq) {
                oldest_inactive_seq = seq;
                recycle_slot = &slot;
            }
        }
    }
    if (!target) {
        target = empty_slot ? empty_slot : (recycle_slot ? recycle_slot : oldest_any);
    }
    if (target) {
        target->client_ptr.store(client_ptr, std::memory_order_relaxed);
        target->sample_rate_hz.store(meta.sample_rate_hz, std::memory_order_relaxed);
        target->bit_depth.store(meta.bit_depth, std::memory_order_relaxed);
        target->channels.store(meta.channels, std::memory_order_relaxed);
        target->is_ieee_float.store(meta.is_ieee_float, std::memory_order_relaxed);
        target->stream_seq.store(g_audio.next_stream_seq.fetch_add(1u, std::memory_order_relaxed),
                                 std::memory_order_relaxed);
        target->last_active_tick_ms.store(0u, std::memory_order_relaxed);
        target->stopped.store(false, std::memory_order_relaxed);
        target->last_buffer.store(nullptr, std::memory_order_relaxed);
        target->last_frames.store(0u, std::memory_order_relaxed);
        target->render_ptr.store(render_ptr, std::memory_order_release);
    }

    std::size_t count = 0;
    for (const auto& slot : g_audio.tracked_streams) {
        if (slot.render_ptr.load(std::memory_order_relaxed) != nullptr) ++count;
    }
    return count;
}

HRESULT STDMETHODCALLTYPE hooked_initialize(
    IAudioClient* self,
    AUDCLNT_SHAREMODE share_mode,
    DWORD stream_flags,
    REFERENCE_TIME buf_dur,
    REFERENCE_TIME periodicity,
    const WAVEFORMATEX* fmt,
    LPCGUID session_guid) {
    constexpr REFERENCE_TIME kMinSharedBufferHns = 500000; // 50 ms jitter cushion in WASAPI Shared Mode (Apple Music defaults to 10 ms even at 192 kHz)
    REFERENCE_TIME effective_buf_dur = buf_dur;
    if (share_mode == AUDCLNT_SHAREMODE_SHARED && buf_dur > 0 && buf_dur < kMinSharedBufferHns) {
        effective_buf_dur = kMinSharedBufferHns;
    }
    HRESULT hr = g_audio.orig_initialize(self, share_mode, stream_flags, effective_buf_dur, periodicity, fmt, session_guid);
    if (FAILED(hr) && effective_buf_dur != buf_dur) {
        effective_buf_dur = buf_dur;
        hr = g_audio.orig_initialize(self, share_mode, stream_flags, buf_dur, periodicity, fmt, session_guid);
    }
    if (fmt) {
        const StreamMeta meta = parse_waveformat(fmt);
        if (SUCCEEDED(hr)) {
            {
                std::scoped_lock lk(g_audio.map_mu);
                g_audio.client_formats[self] = meta;
            }
            for (auto& slot : g_audio.tracked_streams) {
                if (slot.client_ptr.load(std::memory_order_acquire) == self) {
                    slot.sample_rate_hz.store(meta.sample_rate_hz, std::memory_order_relaxed);
                    slot.bit_depth.store(meta.bit_depth, std::memory_order_relaxed);
                    slot.channels.store(meta.channels, std::memory_order_relaxed);
                    slot.is_ieee_float.store(meta.is_ieee_float, std::memory_order_relaxed);
                }
            }
            if (auto* shm = g_audio.shm.get()) {
                shm->wasapi_init_gen.fetch_add(1u, std::memory_order_release);
            }
        }
        std::ostringstream oss;
        oss << "Initialize client=" << self
            << " mode=" << static_cast<int>(share_mode)
            << " flags=0x" << std::hex << stream_flags << std::dec
            << " buf_ms=" << (effective_buf_dur / 10000)
            << "(req=" << (buf_dur / 10000) << ")"
            << " per_ms=" << (periodicity / 10000)
            << " fmt=" << meta.sample_rate_hz << "Hz/" << meta.bit_depth << "b/" << meta.channels << "ch/" << (meta.is_ieee_float ? "flt" : "pcm")
            << " hr=0x" << std::hex << static_cast<std::uint32_t>(hr);
        log_wasapi_diag(oss.str());
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hooked_start(IAudioClient* self) {
    const HRESULT hr = g_audio.orig_start(self);
    if (SUCCEEDED(hr)) {
        g_audio.active_started_client.store(self, std::memory_order_release);
        for (auto& slot : g_audio.tracked_streams) {
            if (slot.client_ptr.load(std::memory_order_acquire) == self) {
                slot.stopped.store(false, std::memory_order_release);
            }
        }
        if (auto* shm = g_audio.shm.get()) {
            shm->wasapi_stream_active.store(1u, std::memory_order_release);
            shm->wasapi_start_tick_ms.store(GetTickCount64(), std::memory_order_release);
        }
    }
    std::ostringstream oss;
    oss << "Start client=" << self << " hr=0x" << std::hex << static_cast<std::uint32_t>(hr);
    log_wasapi_diag(oss.str());
    return hr;
}

HRESULT STDMETHODCALLTYPE hooked_stop(IAudioClient* self) {
    // Immediately mark stopped streams inactive BEFORE/AFTER orig_stop so track/format switches
    // never trip false "Dual WASAPI streams" on the next stream's intro!
    for (auto& slot : g_audio.tracked_streams) {
        if (slot.client_ptr.load(std::memory_order_acquire) == self) {
            slot.stopped.store(true, std::memory_order_release);
            slot.last_active_tick_ms.store(0u, std::memory_order_release);
        }
    }
    const HRESULT hr = g_audio.orig_stop(self);
    if (g_audio.active_started_client.load(std::memory_order_acquire) == self) {
        g_audio.active_started_client.store(nullptr, std::memory_order_release);
        if (auto* shm = g_audio.shm.get()) {
            shm->wasapi_stream_active.store(0u, std::memory_order_release);
        }
    }
    std::ostringstream oss;
    oss << "Stop client=" << self << " hr=0x" << std::hex << static_cast<std::uint32_t>(hr);
    log_wasapi_diag(oss.str());
    return hr;
}

HRESULT STDMETHODCALLTYPE hooked_reset(IAudioClient* self) {
    for (auto& slot : g_audio.tracked_streams) {
        if (slot.client_ptr.load(std::memory_order_acquire) == self) {
            slot.stopped.store(true, std::memory_order_release);
            slot.last_active_tick_ms.store(0u, std::memory_order_release);
        }
    }
    const HRESULT hr = g_audio.orig_reset(self);
    std::ostringstream oss;
    oss << "Reset client=" << self << " hr=0x" << std::hex << static_cast<std::uint32_t>(hr);
    log_wasapi_diag(oss.str());
    return hr;
}

HRESULT STDMETHODCALLTYPE hooked_get_service(IAudioClient* self, REFIID riid, void** ppv) {
    const HRESULT hr = g_audio.orig_get_service(self, riid, ppv);
    if (SUCCEEDED(hr) && ppv && *ppv && IsEqualIID(riid, __uuidof(IAudioRenderClient))) {
        StreamMeta meta = g_audio.default_stream_meta;
        {
            std::scoped_lock lk(g_audio.map_mu);
            const auto it = g_audio.client_formats.find(self);
            if (it != g_audio.client_formats.end()) {
                meta = it->second;
            }
        }
        const std::size_t total_streams = register_tracked_stream(self, *ppv, meta);
        std::ostringstream oss;
        oss << "GetService(RenderClient) client=" << self << " render=" << *ppv << " total_streams=" << total_streams;
        log_wasapi_diag(oss.str());
    }
    return hr;
}

// 100% LOCK-FREE, ALLOCATION-FREE real-time WASAPI GetBuffer hook!
HRESULT STDMETHODCALLTYPE hooked_get_buffer(IAudioRenderClient* self, UINT32 num_frames, BYTE** pp_data) {
    const HRESULT hr = g_audio.orig_get_buffer(self, num_frames, pp_data);
    if (SUCCEEDED(hr) && pp_data && *pp_data) {
        TrackedRenderStream* slot = find_tracked_stream_lockfree(self);
        if (!slot) {
            // Fallback lock-free claim if render client was created before hook install
            for (auto& cand : g_audio.tracked_streams) {
                void* expected = nullptr;
                if (cand.render_ptr.compare_exchange_strong(expected, self, std::memory_order_acq_rel)) {
                    cand.sample_rate_hz.store(g_audio.default_stream_meta.sample_rate_hz, std::memory_order_relaxed);
                    cand.bit_depth.store(g_audio.default_stream_meta.bit_depth, std::memory_order_relaxed);
                    cand.channels.store(g_audio.default_stream_meta.channels, std::memory_order_relaxed);
                    cand.is_ieee_float.store(g_audio.default_stream_meta.is_ieee_float, std::memory_order_relaxed);
                    cand.stream_seq.store(g_audio.next_stream_seq.fetch_add(1u, std::memory_order_relaxed),
                                          std::memory_order_relaxed);
                    cand.stopped.store(false, std::memory_order_release);
                    slot = &cand;
                    break;
                }
            }
        }
        if (slot) {
            slot->last_frames.store(num_frames, std::memory_order_relaxed);
            slot->last_buffer.store(*pp_data, std::memory_order_release);
        }
    }
    return hr;
}

// 100% LOCK-FREE, ALLOCATION-FREE, DISK-I/O-FREE real-time WASAPI ReleaseBuffer hook!
HRESULT STDMETHODCALLTYPE hooked_release_buffer(IAudioRenderClient* self, UINT32 num_frames, DWORD flags) {
    auto* shm = g_audio.shm.get();
    bool input_is_silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
    const std::uint64_t trig_gen = shm ? shm->automix_trigger_gen.load(std::memory_order_acquire) : 0u;
    const bool pending_trigger = (trig_gen != g_audio.last_automix_trigger_gen);
    const bool dj_needs_audio = g_audio.dj_automix.is_mixing() || pending_trigger;
    const bool mic_enabled_now = shm && (shm->sing_mic_enabled.load(std::memory_order_acquire) != 0u);
    const std::uint64_t now_ms = GetTickCount64();
    const bool rate_bridge_needs_audio = g_audio.rate_bridge.is_armed_or_active(now_ms);
    if (input_is_silent) {
        g_audio.last_silent_wasapi_flag_tick_ms.store(now_ms, std::memory_order_release);
        if (!rate_bridge_needs_audio && g_audio.hook_active.load(std::memory_order_acquire)) {
            g_audio.neural_sing.notify_silence_or_pause();
        }
    }

    if (g_audio.hook_active.load(std::memory_order_acquire) &&
        num_frames > 0 && (!input_is_silent || dj_needs_audio || mic_enabled_now || rate_bridge_needs_audio)) {
        StreamMeta meta{};
        bool have_buf = false;
        std::uint32_t active_stream_count = 0u;
        void* oldest_active_stream = nullptr;
        std::uint64_t oldest_seq = UINT64_MAX;
        void* newest_active_stream = nullptr;
        std::uint64_t newest_seq = 0u;

        // Lock-free scan of the fixed 32-slot stream table (~15 ns, zero mutex, zero alloc!)
        for (auto& slot : g_audio.tracked_streams) {
            void* rp = slot.render_ptr.load(std::memory_order_acquire);
            if (!rp) continue;

            if (rp == self) {
                BYTE* buf = slot.last_buffer.exchange(nullptr, std::memory_order_acq_rel);
                if (buf != nullptr) {
                    if (!input_is_silent) {
                        slot.stopped.store(false, std::memory_order_relaxed);
                        slot.last_active_tick_ms.store(now_ms, std::memory_order_relaxed);
                    }
                    meta.sample_rate_hz = slot.sample_rate_hz.load(std::memory_order_relaxed);
                    meta.bit_depth = slot.bit_depth.load(std::memory_order_relaxed);
                    meta.channels = slot.channels.load(std::memory_order_relaxed);
                    meta.is_ieee_float = slot.is_ieee_float.load(std::memory_order_relaxed);
                    meta.stream_seq = slot.stream_seq.load(std::memory_order_relaxed);
                    meta.last_buffer = buf;
                    meta.last_frames = slot.last_frames.load(std::memory_order_relaxed);
                    have_buf = true;
                }
            }

            if (!slot.stopped.load(std::memory_order_acquire)) {
                const std::uint64_t last_tick = slot.last_active_tick_ms.load(std::memory_order_relaxed);
                if (last_tick > 0u && now_ms >= last_tick && (now_ms - last_tick) <= 80u) {
                    ++active_stream_count;
                    const std::uint64_t seq = slot.stream_seq.load(std::memory_order_relaxed);
                    if (seq < oldest_seq) {
                        oldest_seq = seq;
                        oldest_active_stream = rp;
                    }
                    if (seq >= newest_seq) {
                        newest_seq = seq;
                        newest_active_stream = rp;
                    }
                }
            }
        }

        const bool native_ov = g_audio.native_overlap_active.load(std::memory_order_acquire);
        const bool is_dual_streams = (active_stream_count >= 2u);
        const bool was_dual = g_audio.dual_stream_dsp.dual_active.exchange(is_dual_streams, std::memory_order_acq_rel);
        if (is_dual_streams && !was_dual) {
            g_audio.dual_stream_dsp.overlap_epoch.fetch_add(1u, std::memory_order_acq_rel);
            g_audio.dual_stream_dsp.overlap_start_tick_ms.store(now_ms, std::memory_order_release);
            g_audio.dual_stream_dsp.deck_b_vocal_env.store(0.0f, std::memory_order_relaxed);
            if (native_ov) {
                g_audio.pending_dj_cancel.store(true, std::memory_order_release);
            }
            // Defer diagnostic log to background worker (NEVER run std::ofstream on audio thread!)
            g_audio.diag_dual_begin_active.store(active_stream_count, std::memory_order_relaxed);
            g_audio.diag_dual_begin_a.store(oldest_active_stream, std::memory_order_relaxed);
            g_audio.diag_dual_begin_b.store(newest_active_stream, std::memory_order_relaxed);
            g_audio.diag_dual_begin_pending.store(true, std::memory_order_release);
        } else if (!is_dual_streams && was_dual) {
            const std::uint64_t start_ms = g_audio.dual_stream_dsp.overlap_start_tick_ms.load(std::memory_order_acquire);
            const std::uint64_t dur_ms = (now_ms >= start_ms) ? (now_ms - start_ms) : 0u;
            g_audio.dual_stream_dsp.deck_b_vocal_env.store(0.0f, std::memory_order_relaxed);
            g_audio.dual_stream_dsp.last_vocal_duck_db.store(0.0f, std::memory_order_relaxed);
            g_audio.diag_dual_end_active.store(active_stream_count, std::memory_order_relaxed);
            g_audio.diag_dual_end_ms.store(dur_ms, std::memory_order_relaxed);
            g_audio.diag_dual_end_pending.store(true, std::memory_order_release);
        }

        if (shm) {
            shm->dual_wasapi_streams_active.store(active_stream_count, std::memory_order_relaxed);
            shm->avcf_overlap_in_progress.store((is_dual_streams || native_ov) ? 1u : 0u, std::memory_order_relaxed);
        }

        const bool automix_enabled_now = shm && (shm->automix_enabled.load(std::memory_order_acquire) != 0u);
        // Root Cause #4 guard: NEVER run WASAPI dual_stream_dsp when isolated per-item MTMultitrackAudioProcessingTap
        // callbacks (TapTransitionDsp) are already handling the native overlap!
        const bool isolated_taps_active =
            g_audio.isolated_taps_handling_overlap.load(std::memory_order_acquire) ||
            AvcfOverlapController::are_isolated_taps_handling_overlap_global();
        const bool dual_dj_active =
            is_dual_streams && automix_enabled_now && native_ov && !isolated_taps_active;
        const std::uint64_t deglitch_until =
            g_audio.prearm_deglitch_until_tick_ms.load(std::memory_order_acquire);
        const bool prearm_deglitch_active =
            (meta.sample_rate_hz >= 48000u) &&
            ((deglitch_until > 0u && now_ms <= deglitch_until) ||
             AvcfOverlapController::is_prearm_deglitch_window_active_global() ||
             native_ov);
        const bool is_deck_a_stream = !is_dual_streams || (self == oldest_active_stream);
        const bool is_deck_b_stream =
            is_dual_streams && (self == newest_active_stream) && (newest_active_stream != oldest_active_stream);
        const bool is_aux_stream = is_dual_streams && !is_deck_a_stream && !is_deck_b_stream;
        float dual_progress = 0.0f;
        if (dual_dj_active) {
            const std::uint64_t start_ms = g_audio.dual_stream_dsp.overlap_start_tick_ms.load(std::memory_order_acquire);
            float planned_s = shm ? shm->planned_advance_sec.load(std::memory_order_relaxed) : 0.0f;
            if (planned_s < 2.0f && shm) {
                planned_s = shm->avcf_readback_advance_sec.load(std::memory_order_relaxed);
            }
            if (planned_s < 2.0f && shm) {
                planned_s = shm->automix_blend_seconds.load(std::memory_order_relaxed);
            }
            planned_s = std::clamp(planned_s, 4.0f, 24.0f);
            const double elapsed_s = (now_ms >= start_ms) ? (static_cast<double>(now_ms - start_ms) / 1000.0) : 0.0;
            dual_progress = static_cast<float>(std::clamp(elapsed_s / static_cast<double>(planned_s), 0.0, 1.0));
        }

        if (have_buf && meta.last_buffer != nullptr && !is_aux_stream) {
            const auto t0 = std::chrono::steady_clock::now();
            const bool is_stereo = (meta.channels == 2);
            const bool spatial_bypass = (meta.channels > 2);
            const bool native_avcf_attached =
                shm && (shm->avcf_native_overlap_active.load(std::memory_order_acquire) != 0u);
            // Skip 18 MB single-stream capture_ring_ writes whenever native FigPlayerOverlap is active!
            const bool need_loop_capture = !native_avcf_attached;

            float pre_pl = 0.0f, pre_pr = 0.0f;
            float post_pl = 0.0f, post_pr = 0.0f;
            float rms_l = 0.0f, rms_r = 0.0f;
            float lufs = -70.0f;

            if (is_stereo && (meta.is_ieee_float || meta.bit_depth == 16)) {
                const double fs = static_cast<double>(meta.sample_rate_hz);
                if (is_deck_b_stream) {
                    if (std::abs(g_audio.prepared_rate_hz_b.load(std::memory_order_relaxed) - fs) > 1.0) {
                        g_audio.dsp_deck_b.prepare(fs);
                        g_audio.fx_rack_deck_b.prepare(fs, 2u);
                        g_audio.prepared_rate_hz_b.store(fs, std::memory_order_relaxed);
                    }
                } else {
                    if (std::abs(g_audio.prepared_rate_hz.load(std::memory_order_relaxed) - fs) > 1.0) {
                        // Zero-allocation real-time rate reconfiguration (NEVER calls 33 MB dj_automix.prepare()!)
                        g_audio.dsp.prepare(fs);
                        g_audio.fx_rack.prepare(fs, 2u);
                        g_audio.dj_automix.reconfigure_sample_rate_rt(fs);
                        g_audio.prepared_rate_hz.store(fs, std::memory_order_relaxed);
                    }
                    if (!is_dual_streams && g_audio.pending_dj_cancel.exchange(false, std::memory_order_acq_rel)) {
                        g_audio.dj_automix.cancel_transition();
                    }
                }
                if (shm && !is_dual_streams) {
                    const std::uint64_t hgen = shm->hint_generation.load(std::memory_order_acquire);
                    if (hgen != g_audio.last_hint_gen) {
                        g_audio.last_hint_gen = hgen;
                        const float hbpm = shm->hint_bpm.load(std::memory_order_relaxed);
                        const int hcnum = shm->hint_camelot_num.load(std::memory_order_relaxed);
                        const char hclet = (shm->hint_camelot_is_major.load(std::memory_order_relaxed) != 0) ? 'B' : 'A';
                        g_audio.dj_automix.seed_known_track_hint(hbpm, hcnum, hclet);
                    }
                    const std::uint64_t pb_gen = shm->automix_prebloom_gen.load(std::memory_order_acquire);
                    if (pb_gen != g_audio.last_automix_prebloom_gen) {
                        g_audio.last_automix_prebloom_gen = pb_gen;
                        const float blend_s = std::clamp(
                            shm->automix_blend_seconds.load(std::memory_order_acquire), 3.0f, 12.0f);
                        const std::uint32_t st_raw = shm->automix_style.load(std::memory_order_acquire);
                        const auto style = (st_raw == 1u) ? betteram::core::DjMixStyle::BassSwap
                                         : (st_raw == 2u) ? betteram::core::DjMixStyle::EchoWash
                                         : (st_raw == 3u) ? betteram::core::DjMixStyle::SmoothCrossfade
                                                          : betteram::core::DjMixStyle::SmartAuto;
                        g_audio.dj_automix.begin_prebloom(blend_s, style);
                    }
                    if (trig_gen != g_audio.last_automix_trigger_gen) {
                        g_audio.last_automix_trigger_gen = trig_gen;
                        const float blend_s = std::clamp(
                            shm->automix_blend_seconds.load(std::memory_order_acquire), 3.0f, 12.0f);
                        const std::uint32_t st_raw = shm->automix_style.load(std::memory_order_acquire);
                        const auto style = (st_raw == 1u) ? betteram::core::DjMixStyle::BassSwap
                                         : (st_raw == 2u) ? betteram::core::DjMixStyle::EchoWash
                                         : (st_raw == 3u) ? betteram::core::DjMixStyle::SmoothCrossfade
                                                          : betteram::core::DjMixStyle::SmartAuto;
                        g_audio.dj_automix.begin_transition(blend_s, style);
                    }
                    const std::uint64_t tb_gen = shm->automix_track_b_ready_gen.load(std::memory_order_acquire);
                    if (tb_gen != g_audio.last_automix_track_b_gen) {
                        g_audio.last_automix_track_b_gen = tb_gen;
                        g_audio.dj_automix.notify_track_b_ready();
                    }
                }
            }

            if (is_stereo && meta.is_ieee_float && meta.bit_depth == 32) {
                auto* pcm = reinterpret_cast<float*>(meta.last_buffer);
                const double fs = static_cast<double>(meta.sample_rate_hz);
                const bool use_deck_b_dsp = is_deck_b_stream;
                const bool bypass_dsp = g_audio.dsp_bypass.load(std::memory_order_acquire);
                auto& active_fx_rack = use_deck_b_dsp ? g_audio.fx_rack_deck_b : g_audio.fx_rack;
                const auto sing_routing = read_shm_sing_routing_lockfree(shm);
                auto live_fx_cfg = read_shm_effects_config_lockfree(shm);
                if (sing_routing.bypass_legacy_fx_sing) {
                    live_fx_cfg.sing_karaoke_enabled = false;
                    live_fx_cfg.sing_vocal_isolate = false;
                }
                active_fx_rack.set_config(live_fx_cfg);

                // Sync audio DSP effects mask directly lock-free on the WASAPI audio thread (< 10 ms live response!).
                std::uint64_t fx_mask_now = g_audio.active_effects_mask.load(std::memory_order_acquire);
                if (shm && shm->control_generation.load(std::memory_order_acquire) > 0u) {
                    std::uint64_t raw_m = shm->effects_enabled_mask.load(std::memory_order_acquire);
                    if (shm->night_mode_enabled.load(std::memory_order_acquire) != 0u) {
                        raw_m |= betteram::core::playback_effect_bit(betteram::core::PlaybackEffectId::LateNightWhisper);
                    }
                    const std::uint64_t shm_audio_m = raw_m & betteram::core::kAudioDspEffectsMask;
                    if (shm_audio_m != fx_mask_now) {
                        if (fx_mask_now != 0ULL && shm_audio_m == 0ULL) {
                            g_audio.fx_tail_until_tick_ms.store(now_ms + 1500u, std::memory_order_release);
                        }
                        fx_mask_now = shm_audio_m;
                        g_audio.active_effects_mask.store(shm_audio_m, std::memory_order_release);
                    }
                    active_fx_rack.set_enabled_mask(shm_audio_m);
                }

                const bool cfg_fx_active =
                    live_fx_cfg.sing_karaoke_enabled ||
                    live_fx_cfg.sing_vocal_isolate ||
                    live_fx_cfg.atmos_leveler_enabled;
                const std::uint64_t fx_tail_until = g_audio.fx_tail_until_tick_ms.load(std::memory_order_acquire);
                const bool fx_active = (fx_mask_now != 0ULL) || cfg_fx_active || !active_fx_rack.is_bypassed() || (now_ms <= fx_tail_until);

                bool run_neural_sing = false;
                betteram::core::NeuralSingParams eff_sing_params = sing_routing.params;
                if (!use_deck_b_dsp) {
                    if (sing_routing.use_neural_sing) {
                        g_audio.neural_sing_was_active = true;
                        run_neural_sing = true;
                    } else if (g_audio.neural_sing_was_active) {
                        g_audio.neural_sing_was_active = false;
                        g_audio.neural_sing_tail_until_tick_ms = now_ms + 120u;
                        eff_sing_params.enabled = false;
                        eff_sing_params.pitch_semitones = 0;
                        run_neural_sing = true;
                    } else if (now_ms <= g_audio.neural_sing_tail_until_tick_ms) {
                        eff_sing_params.enabled = false;
                        eff_sing_params.pitch_semitones = 0;
                        run_neural_sing = true;
                    }
                }
                const bool run_mic_mix = !use_deck_b_dsp && sing_routing.mic_enabled;
                const bool rate_bridge_armed = !use_deck_b_dsp && g_audio.rate_bridge.is_armed_or_active(now_ms);

                const float target_fade = shm
                    ? std::clamp(shm->live_fade_gain_target.load(std::memory_order_acquire), 0.0f, 1.0f)
                    : 1.0f;
                float& fade_gain = use_deck_b_dsp ? g_audio.current_fade_gain_b : g_audio.current_fade_gain;
                if (target_fade >= 0.9999f && std::abs(fade_gain - 1.0f) <= 1e-4f) {
                    fade_gain = 1.0f;
                }
                const bool fade_active = (std::abs(fade_gain - target_fade) > 1e-4f || target_fade < 0.999f);
                const bool was_mixing = !is_dual_streams && g_audio.dj_automix.is_mixing();

                // Fast 100% bit-transparent single-pass path when DSP & FX are bypassed and no mix/fade/deglitch/sing/bridge modifies PCM!
                const bool read_only_transparent =
                    bypass_dsp && !fx_active && !dual_dj_active && !was_mixing && !fade_active &&
                    !input_is_silent && !prearm_deglitch_active && !run_neural_sing && !run_mic_mix &&
                    !rate_bridge_armed;

                if (read_only_transparent) {
                    if (!use_deck_b_dsp) {
                        g_audio.rate_bridge.configure_for_sr(meta.sample_rate_hz);
                        g_audio.rate_bridge.prime_live(pcm, num_frames);
                    }
                    if (!is_dual_streams) {
                        g_audio.dj_automix.process_interleaved_stereo(
                            pcm, num_frames, need_loop_capture, false, true);
                    }
                    double sq_l = 0.0, sq_r = 0.0;
                    for (UINT32 i = 0; i < num_frames; ++i) {
                        const float l = pcm[2u * i];
                        const float r = pcm[2u * i + 1u];
                        pre_pl = std::max(pre_pl, std::abs(l));
                        pre_pr = std::max(pre_pr, std::abs(r));
                        sq_l += static_cast<double>(l) * static_cast<double>(l);
                        sq_r += static_cast<double>(r) * static_cast<double>(r);
                    }
                    post_pl = pre_pl;
                    post_pr = pre_pr;
                    rms_l = static_cast<float>(std::sqrt(sq_l / static_cast<double>(num_frames)));
                    rms_r = static_cast<float>(std::sqrt(sq_r / static_cast<double>(num_frames)));
                    const double mean_sq = 0.5 * (sq_l + sq_r) / static_cast<double>(num_frames);
                    lufs = (mean_sq > 1e-10) ? static_cast<float>(-0.691 + 10.0 * std::log10(mean_sq)) : -70.0f;
                    if (!use_deck_b_dsp) {
                        update_10band_spectrum(pcm, num_frames, fs);
                        g_audio.vis_analyzer.process_interleaved(pcm, num_frames, 2u, fs, shm);
                        if (g_audio.mixtape_recorder.is_recording()) {
                            g_audio.mixtape_recorder.push_interleaved_f32(pcm, num_frames, 2u, meta.sample_rate_hz);
                        }
                    }
                } else {
                    if (input_is_silent) {
                        std::memset(pcm, 0, static_cast<std::size_t>(num_frames) * 2u * sizeof(float));
                    } else {
                        for (UINT32 i = 0; i < num_frames; ++i) {
                            pre_pl = std::max(pre_pl, std::abs(pcm[2u * i]));
                            pre_pr = std::max(pre_pr, std::abs(pcm[2u * i + 1u]));
                        }
                        // Root Cause #1B fix: clean FigPlayerOverlap + Resampler2 400 Hz / 100 Hz / burst
                        // sinc impulses strictly during pre-arm & active overlap (0 allocs, bounded C1 Hermite).
                        if (prearm_deglitch_active && !use_deck_b_dsp) {
                            g_audio.deglitcher_was_active = true;
                            g_audio.prearm_deglitcher.process_stereo_f32(pcm, num_frames, meta.sample_rate_hz);
                        } else if (g_audio.deglitcher_was_active && !use_deck_b_dsp) {
                            g_audio.deglitcher_was_active = false;
                            g_audio.prearm_deglitcher.reset();
                        }
                    }

                    // Seamless zero-silence continuity bridge across CoreMedia AVCFPlayerSetRate flushes!
                    if (!use_deck_b_dsp) {
                        const float in_pk = std::max(pre_pl, pre_pr);
                        if (g_audio.rate_bridge.process_stereo_f32(
                                pcm, num_frames, meta.sample_rate_hz, now_ms, input_is_silent, in_pk)) {
                            input_is_silent = false;
                            flags &= ~static_cast<DWORD>(AUDCLNT_BUFFERFLAGS_SILENT);
                            pre_pl = 0.0f;
                            pre_pr = 0.0f;
                            for (UINT32 i = 0; i < num_frames; ++i) {
                                pre_pl = std::max(pre_pl, std::abs(pcm[2u * i]));
                                pre_pr = std::max(pre_pr, std::abs(pcm[2u * i + 1u]));
                            }
                        }
                    }

                    if (is_dual_streams) {
                        if (dual_dj_active && !input_is_silent) {
                            if (is_deck_a_stream) {
                                g_audio.dual_stream_dsp.process_deck_a(pcm, num_frames, fs, dual_progress);
                            } else if (is_deck_b_stream) {
                                g_audio.dual_stream_dsp.process_deck_b(pcm, num_frames, fs, dual_progress);
                            }
                        }
                    } else {
                        g_audio.dj_automix.process_interleaved_stereo(
                            pcm, num_frames, need_loop_capture, input_is_silent, true);
                        if (was_mixing && input_is_silent) {
                            flags &= ~static_cast<DWORD>(AUDCLNT_BUFFERFLAGS_SILENT);
                        }
                    }

                    if (!bypass_dsp) {
                        if (use_deck_b_dsp) {
                            g_audio.dsp_deck_b.process_interleaved_stereo(pcm, num_frames);
                        } else {
                            g_audio.dsp.process_interleaved_stereo(pcm, num_frames);
                        }
                    }

                    if (fx_active && !input_is_silent) {
                        active_fx_rack.process_interleaved_f32(pcm, 2u, num_frames);
                    }

                    if (run_neural_sing && !input_is_silent) {
                        g_audio.neural_sing.process_stereo_f32(pcm, num_frames, meta.sample_rate_hz, eff_sing_params);
                    }

                    if (run_mic_mix) {
                        g_audio.mic_studio.mix_into_output_f32(pcm, num_frames, 2u, meta.sample_rate_hz);
                        if (input_is_silent) {
                            flags &= ~static_cast<DWORD>(AUDCLNT_BUFFERFLAGS_SILENT);
                        }
                    }

                    if (fade_active) {
                        const float step_coeff = 1.0f - std::exp(-1.0f / static_cast<float>(std::max(1000.0, fs * 0.08)));
                        for (UINT32 i = 0; i < num_frames; ++i) {
                            fade_gain += (target_fade - fade_gain) * step_coeff;
                            pcm[2u * i] *= fade_gain;
                            pcm[2u * i + 1u] *= fade_gain;
                        }
                    }

                    // Transparent overlap soft-clip safety ceiling: prevents two loud summed tracks
                    // (+3 dB equal-power overlap + custom EQ boost) from flat-top hard-clipping at +-1.0f
                    // in WASAPI/Windows mixer. 100% bit-exact pass-through for every sample <= 0.92f!
                    if ((native_ov || prearm_deglitch_active) && !input_is_silent) {
                        constexpr float kKnee = 0.92f;
                        constexpr float kHead = 0.072f;
                        constexpr float kInvHead = 1.0f / kHead;
                        const std::size_t n_samp = static_cast<std::size_t>(num_frames) * 2u;
                        for (std::size_t k = 0; k < n_samp; ++k) {
                            const float s = pcm[k];
                            const float a = std::abs(s);
                            if (a > kKnee) {
                                const float shaped = kKnee + kHead * std::tanh((a - kKnee) * kInvHead);
                                pcm[k] = (s >= 0.0f) ? shaped : -shaped;
                            }
                        }
                    }

                    double sq_l = 0.0, sq_r = 0.0;
                    for (UINT32 i = 0; i < num_frames; ++i) {
                        const float l = pcm[2u * i];
                        const float r = pcm[2u * i + 1u];
                        post_pl = std::max(post_pl, std::abs(l));
                        post_pr = std::max(post_pr, std::abs(r));
                        sq_l += static_cast<double>(l) * static_cast<double>(l);
                        sq_r += static_cast<double>(r) * static_cast<double>(r);
                    }
                    rms_l = static_cast<float>(std::sqrt(sq_l / static_cast<double>(num_frames)));
                    rms_r = static_cast<float>(std::sqrt(sq_r / static_cast<double>(num_frames)));
                    const double mean_sq = 0.5 * (sq_l + sq_r) / static_cast<double>(num_frames);
                    lufs = (mean_sq > 1e-10) ? static_cast<float>(-0.691 + 10.0 * std::log10(mean_sq)) : -70.0f;

                    if (!use_deck_b_dsp) {
                        update_10band_spectrum(pcm, num_frames, fs);
                        g_audio.vis_analyzer.process_interleaved(pcm, num_frames, 2u, fs, shm);
                        if (g_audio.mixtape_recorder.is_recording()) {
                            g_audio.mixtape_recorder.push_interleaved_f32(pcm, num_frames, 2u, meta.sample_rate_hz);
                        }
                    }
                }
            } else if (is_stereo && !meta.is_ieee_float && meta.bit_depth == 16) {
                // 16-bit PCM fallback (chunked on fixed stack/scratch buffer, zero heap allocs).
                auto* pcm16 = reinterpret_cast<std::int16_t*>(meta.last_buffer);
                const double fs = static_cast<double>(meta.sample_rate_hz);
                const bool use_deck_b_dsp = is_deck_b_stream;
                const bool bypass_dsp = g_audio.dsp_bypass.load(std::memory_order_acquire);
                auto& active_fx_rack = use_deck_b_dsp ? g_audio.fx_rack_deck_b : g_audio.fx_rack;
                const auto sing_routing = read_shm_sing_routing_lockfree(shm);
                auto live_fx_cfg = read_shm_effects_config_lockfree(shm);
                if (sing_routing.bypass_legacy_fx_sing) {
                    live_fx_cfg.sing_karaoke_enabled = false;
                    live_fx_cfg.sing_vocal_isolate = false;
                }
                active_fx_rack.set_config(live_fx_cfg);
                const bool cfg_fx_active =
                    live_fx_cfg.sing_karaoke_enabled ||
                    live_fx_cfg.sing_vocal_isolate ||
                    live_fx_cfg.atmos_leveler_enabled;
                const std::uint64_t fx_mask_now = g_audio.active_effects_mask.load(std::memory_order_acquire);
                const std::uint64_t fx_tail_until = g_audio.fx_tail_until_tick_ms.load(std::memory_order_acquire);
                const bool fx_active = (fx_mask_now != 0ULL) || cfg_fx_active || !active_fx_rack.is_bypassed() || (now_ms <= fx_tail_until);

                bool run_neural_sing = false;
                betteram::core::NeuralSingParams eff_sing_params = sing_routing.params;
                if (!use_deck_b_dsp) {
                    if (sing_routing.use_neural_sing) {
                        g_audio.neural_sing_was_active = true;
                        run_neural_sing = true;
                    } else if (g_audio.neural_sing_was_active) {
                        g_audio.neural_sing_was_active = false;
                        g_audio.neural_sing_tail_until_tick_ms = now_ms + 120u;
                        eff_sing_params.enabled = false;
                        eff_sing_params.pitch_semitones = 0;
                        run_neural_sing = true;
                    } else if (now_ms <= g_audio.neural_sing_tail_until_tick_ms) {
                        eff_sing_params.enabled = false;
                        eff_sing_params.pitch_semitones = 0;
                        run_neural_sing = true;
                    }
                }
                const bool run_mic_mix = !use_deck_b_dsp && sing_routing.mic_enabled;

                const float target_fade = shm
                    ? std::clamp(shm->live_fade_gain_target.load(std::memory_order_acquire), 0.0f, 1.0f)
                    : 1.0f;
                float& fade_gain = use_deck_b_dsp ? g_audio.current_fade_gain_b : g_audio.current_fade_gain;
                if (target_fade >= 0.9999f && std::abs(fade_gain - 1.0f) <= 1e-4f) {
                    fade_gain = 1.0f;
                }
                const bool fade_active = (std::abs(fade_gain - target_fade) > 1e-4f || target_fade < 0.999f);
                const float fade_step_coeff = 1.0f - std::exp(-1.0f / static_cast<float>(std::max(1000.0, fs * 0.08)));

                auto& scratch = use_deck_b_dsp ? g_audio.scratch_stereo_b : g_audio.scratch_stereo;
                constexpr UINT32 kChunk = 1024u;
                for (UINT32 off = 0; off < num_frames; off += kChunk) {
                    const UINT32 cnt = std::min<UINT32>(kChunk, num_frames - off);
                    for (UINT32 i = 0; i < cnt * 2u; ++i) {
                        const float v = input_is_silent ? 0.0f : (static_cast<float>(pcm16[(off * 2u) + i]) / 32768.0f);
                        scratch[i] = v;
                        if ((i & 1u) == 0) pre_pl = std::max(pre_pl, std::abs(v));
                        else pre_pr = std::max(pre_pr, std::abs(v));
                    }
                    if (is_dual_streams) {
                        if (dual_dj_active && !input_is_silent) {
                            if (is_deck_a_stream) {
                                g_audio.dual_stream_dsp.process_deck_a(
                                    scratch.data(), cnt, fs, dual_progress);
                            } else if (is_deck_b_stream) {
                                g_audio.dual_stream_dsp.process_deck_b(
                                    scratch.data(), cnt, fs, dual_progress);
                            }
                        }
                    } else {
                        g_audio.dj_automix.process_interleaved_stereo(
                            scratch.data(), cnt, need_loop_capture, input_is_silent, true);
                    }
                    if (!bypass_dsp) {
                        if (use_deck_b_dsp) {
                            g_audio.dsp_deck_b.process_interleaved_stereo(scratch.data(), cnt);
                        } else {
                            g_audio.dsp.process_interleaved_stereo(scratch.data(), cnt);
                        }
                    }
                    if (fx_active && !input_is_silent) {
                        active_fx_rack.process_interleaved_f32(scratch.data(), 2u, cnt);
                    }
                    if (run_neural_sing && !input_is_silent) {
                        g_audio.neural_sing.process_stereo_f32(scratch.data(), cnt, meta.sample_rate_hz, eff_sing_params);
                    }
                    if (run_mic_mix) {
                        g_audio.mic_studio.mix_into_output_f32(scratch.data(), cnt, 2u, meta.sample_rate_hz);
                    }
                    if (fade_active) {
                        for (UINT32 i = 0; i < cnt; ++i) {
                            fade_gain += (target_fade - fade_gain) * fade_step_coeff;
                            scratch[2u * i] *= fade_gain;
                            scratch[2u * i + 1u] *= fade_gain;
                        }
                    }
                    if (!bypass_dsp || fx_active || fade_active || run_neural_sing || run_mic_mix ||
                        (!is_dual_streams && g_audio.dj_automix.is_mixing()) || dual_dj_active) {
                        for (UINT32 i = 0; i < cnt * 2u; ++i) {
                            const float clamped = std::clamp(scratch[i], -1.0f, 0.999969f);
                            pcm16[(off * 2u) + i] = static_cast<std::int16_t>(std::lround(clamped * 32767.0f));
                        }
                    }
                    for (UINT32 i = 0; i < cnt; ++i) {
                        post_pl = std::max(post_pl, std::abs(scratch[2 * i]));
                        post_pr = std::max(post_pr, std::abs(scratch[2 * i + 1]));
                    }
                    if (!use_deck_b_dsp) {
                        if (off == 0) {
                            update_10band_spectrum(scratch.data(), cnt, fs);
                            g_audio.vis_analyzer.process_interleaved(scratch.data(), cnt, 2u, fs, shm);
                        }
                        if (g_audio.mixtape_recorder.is_recording()) {
                            g_audio.mixtape_recorder.push_interleaved_f32(scratch.data(), cnt, 2u, meta.sample_rate_hz);
                        }
                    }
                }
                if ((g_audio.dj_automix.is_mixing() || run_mic_mix) && input_is_silent) {
                    flags &= ~static_cast<DWORD>(AUDCLNT_BUFFERFLAGS_SILENT);
                }
                rms_l = post_pl * 0.7f;
                rms_r = post_pr * 0.7f;
            } else if (meta.channels > 2u && meta.channels <= 16u &&
                       meta.is_ieee_float && meta.bit_depth == 32u && (!input_is_silent || mic_enabled_now)) {
                // Multichannel / Dolby Atmos real-time path for BetterAM Sing Pro (L/R neural/pitch + mic,
                // LFE ch 3 & surrounds 100% untouched) & ITU-R BS.1770 K-weighted Atmos Loudness Leveler.
                // Remains 100% bit-exact zero-write passthrough whenever all multichannel DSP configs are OFF!
                auto* pcm = reinterpret_cast<float*>(meta.last_buffer);
                const std::uint32_t ch = meta.channels;
                const auto sing_routing = read_shm_sing_routing_lockfree(shm);
                auto live_fx_cfg_mc = read_shm_effects_config_lockfree(shm);
                if (sing_routing.bypass_legacy_fx_sing) {
                    live_fx_cfg_mc.sing_karaoke_enabled = false;
                    live_fx_cfg_mc.sing_vocal_isolate = false;
                }
                auto& active_fx_rack = is_deck_b_stream ? g_audio.fx_rack_deck_b : g_audio.fx_rack;
                active_fx_rack.set_config(live_fx_cfg_mc);
                const bool mc_cfg_active =
                    live_fx_cfg_mc.sing_karaoke_enabled ||
                    live_fx_cfg_mc.sing_vocal_isolate ||
                    live_fx_cfg_mc.atmos_leveler_enabled;

                bool run_neural_sing = false;
                betteram::core::NeuralSingParams eff_sing_params = sing_routing.params;
                if (!is_deck_b_stream) {
                    if (sing_routing.use_neural_sing) {
                        g_audio.neural_sing_was_active = true;
                        run_neural_sing = true;
                    } else if (g_audio.neural_sing_was_active) {
                        g_audio.neural_sing_was_active = false;
                        g_audio.neural_sing_tail_until_tick_ms = now_ms + 120u;
                        eff_sing_params.enabled = false;
                        eff_sing_params.pitch_semitones = 0;
                        run_neural_sing = true;
                    } else if (now_ms <= g_audio.neural_sing_tail_until_tick_ms) {
                        eff_sing_params.enabled = false;
                        eff_sing_params.pitch_semitones = 0;
                        run_neural_sing = true;
                    }
                }
                const bool run_mic_mix = !is_deck_b_stream && sing_routing.mic_enabled;

                if (input_is_silent) {
                    std::memset(pcm, 0, static_cast<std::size_t>(num_frames) * ch * sizeof(float));
                } else {
                    for (UINT32 i = 0; i < num_frames; ++i) {
                        pre_pl = std::max(pre_pl, std::abs(pcm[static_cast<std::size_t>(i) * ch]));
                        pre_pr = std::max(pre_pr, std::abs(pcm[static_cast<std::size_t>(i) * ch + 1u]));
                    }
                }
                if (!input_is_silent && (mc_cfg_active || !active_fx_rack.is_bypassed())) {
                    active_fx_rack.process_interleaved_f32(pcm, ch, num_frames);
                }
                if (!input_is_silent && run_neural_sing) {
                    constexpr UINT32 kMcChunk = 1024u;
                    for (UINT32 off = 0; off < num_frames; off += kMcChunk) {
                        const UINT32 cnt = std::min<UINT32>(kMcChunk, num_frames - off);
                        for (UINT32 i = 0; i < cnt; ++i) {
                            const std::size_t base = static_cast<std::size_t>(off + i) * ch;
                            g_audio.scratch_mc_lr[2u * i] = pcm[base];
                            g_audio.scratch_mc_lr[2u * i + 1u] = pcm[base + 1u];
                        }
                        g_audio.neural_sing.process_stereo_f32(
                            g_audio.scratch_mc_lr.data(), cnt, meta.sample_rate_hz, eff_sing_params);
                        for (UINT32 i = 0; i < cnt; ++i) {
                            const std::size_t base = static_cast<std::size_t>(off + i) * ch;
                            pcm[base] = g_audio.scratch_mc_lr[2u * i];
                            pcm[base + 1u] = g_audio.scratch_mc_lr[2u * i + 1u];
                        }
                    }
                }
                if (run_mic_mix) {
                    g_audio.mic_studio.mix_into_output_f32(pcm, num_frames, ch, meta.sample_rate_hz);
                    if (input_is_silent) {
                        flags &= ~static_cast<DWORD>(AUDCLNT_BUFFERFLAGS_SILENT);
                    }
                }
                double sq_l = 0.0, sq_r = 0.0;
                for (UINT32 i = 0; i < num_frames; ++i) {
                    const float l = pcm[static_cast<std::size_t>(i) * ch];
                    const float r = pcm[static_cast<std::size_t>(i) * ch + 1u];
                    post_pl = std::max(post_pl, std::abs(l));
                    post_pr = std::max(post_pr, std::abs(r));
                    sq_l += static_cast<double>(l) * static_cast<double>(l);
                    sq_r += static_cast<double>(r) * static_cast<double>(r);
                }
                rms_l = static_cast<float>(std::sqrt(sq_l / static_cast<double>(num_frames)));
                rms_r = static_cast<float>(std::sqrt(sq_r / static_cast<double>(num_frames)));
                const double mean_sq = 0.5 * (sq_l + sq_r) / static_cast<double>(num_frames);
                lufs = (mean_sq > 1e-10) ? static_cast<float>(-0.691 + 10.0 * std::log10(mean_sq)) : -70.0f;
                if (!is_deck_b_stream) {
                    g_audio.vis_analyzer.process_interleaved(
                        pcm, num_frames, ch, static_cast<double>(meta.sample_rate_hz), shm);
                    if (g_audio.mixtape_recorder.is_recording()) {
                        g_audio.mixtape_recorder.push_interleaved_f32(pcm, num_frames, ch, meta.sample_rate_hz);
                    }
                }
            }

            const auto elapsed_us = static_cast<std::uint32_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0).count());

            if (shm) {
                const float pre_max_pk = std::max(pre_pl, pre_pr);
                if (!input_is_silent && pre_max_pk >= 0.0003f) {
                    g_audio.last_nonzero_wasapi_pcm_tick_ms.store(now_ms, std::memory_order_release);
                } else if (pre_max_pk < 0.0001f) {
                    g_audio.last_silent_wasapi_flag_tick_ms.store(now_ms, std::memory_order_release);
                }
                if (is_deck_b_stream) {
                    if (dual_dj_active) {
                        shm->deck_b_level.store(
                            g_audio.dual_stream_dsp.last_deck_b_level.load(std::memory_order_relaxed),
                            std::memory_order_relaxed);
                    }
                    shm->buffers_processed.fetch_add(1u, std::memory_order_relaxed);
                    shm->last_audio_tick_ms.store(GetTickCount64(), std::memory_order_release);
                } else {
                    const auto dj = g_audio.dj_automix.telemetry();
                    shm->sample_rate_hz.store(meta.sample_rate_hz, std::memory_order_relaxed);
                    shm->bit_depth.store(meta.bit_depth, std::memory_order_relaxed);
                    shm->channels.store(meta.channels, std::memory_order_relaxed);
                    shm->is_ieee_float.store(meta.is_ieee_float ? 1u : 0u, std::memory_order_relaxed);
                    shm->spatial_bypassed.store(spatial_bypass ? 1u : 0u, std::memory_order_relaxed);
                    shm->last_dsp_us.store(elapsed_us, std::memory_order_relaxed);
                    shm->wsola_stretch_ratio.store(dj.wsola_stretch, std::memory_order_relaxed);
                    if (dual_dj_active) {
                        shm->vocal_duck_db.store(
                            g_audio.dual_stream_dsp.last_vocal_duck_db.load(std::memory_order_relaxed),
                            std::memory_order_relaxed);
                        shm->automix_phase.store(static_cast<std::uint32_t>(betteram::core::DjMixPhase::Blending),
                                                 std::memory_order_relaxed);
                        shm->automix_progress.store(dual_progress, std::memory_order_relaxed);
                        shm->deck_a_level.store(
                            g_audio.dual_stream_dsp.last_deck_a_level.load(std::memory_order_relaxed),
                            std::memory_order_relaxed);
                        shm->deck_b_level.store(
                            g_audio.dual_stream_dsp.last_deck_b_level.load(std::memory_order_relaxed),
                            std::memory_order_relaxed);
                    } else if (native_ov) {
                        const float np = std::clamp(
                            g_audio.native_overlap_progress.load(std::memory_order_relaxed), 0.0f, 1.0f);
                        const float pk = std::clamp(std::max(post_pl, post_pr), 0.0f, 1.0f);
                        shm->vocal_duck_db.store(0.0f, std::memory_order_relaxed);
                        shm->automix_phase.store(static_cast<std::uint32_t>(betteram::core::DjMixPhase::Blending),
                                                 std::memory_order_relaxed);
                        shm->automix_progress.store(np, std::memory_order_relaxed);
                        shm->deck_a_level.store(std::clamp((1.0f - np) * pk, 0.0f, 1.0f), std::memory_order_relaxed);
                        shm->deck_b_level.store(std::clamp(np * pk, 0.0f, 1.0f), std::memory_order_relaxed);
                    } else {
                        shm->vocal_duck_db.store(dj.vocal_duck_db, std::memory_order_relaxed);
                        shm->automix_phase.store(static_cast<std::uint32_t>(dj.phase), std::memory_order_relaxed);
                        shm->automix_progress.store(dj.progress, std::memory_order_relaxed);
                        shm->deck_a_level.store(dj.deck_a_level, std::memory_order_relaxed);
                        shm->deck_b_level.store(dj.deck_b_level, std::memory_order_relaxed);
                    }
                    shm->automix_archetype.store(static_cast<std::uint32_t>(dj.active_archetype), std::memory_order_relaxed);
                    // Note: BPM, Camelot key, live_key_label (std::string), and rolling/short energy
                    // are published OFF the audio thread in sync_avcf_controls() -> zero allocations here!
                    shm->pre_peak_l = pre_pl;
                    shm->pre_peak_r = pre_pr;
                    shm->post_peak_l = post_pl;
                    shm->post_peak_r = post_pr;
                    shm->rms_l = rms_l;
                    shm->rms_r = rms_r;
                    shm->momentary_lufs = lufs;
                    shm->band_energy = g_audio.smooth_bands;
                    shm->buffers_processed.fetch_add(1u, std::memory_order_relaxed);
                    shm->last_audio_tick_ms.store(GetTickCount64(), std::memory_order_release);
                }
            }
        }
    }
    return g_audio.orig_release_buffer(self, num_frames, flags);
}

std::array<float, kEqBandCount> parse_custom_csv(const std::string& csv) {
    std::array<float, kEqBandCount> out{};
    if (csv.empty()) return out;
    std::stringstream ss(csv);
    std::string tok;
    std::size_t idx = 0;
    while (std::getline(ss, tok, ',') && idx < kEqBandCount) {
        try {
            out[idx] = std::clamp(std::stof(tok), -12.0f, 12.0f);
        } catch (...) {
            out[idx] = 0.0f;
        }
        ++idx;
    }
    return out;
}

} // namespace

std::array<float, kEqBandCount> compute_profile_10band_response_db(
    const betteram::core::DspProfile& profile,
    double sample_rate_hz) noexcept {
    std::array<float, kEqBandCount> resp{};
    if (!profile.eq_enabled) return resp;
    for (std::size_t i = 0; i < kEqBandCount; ++i) {
        double sum = 0.0;
        for (const auto& b : profile.bands) {
            sum += eval_biquad_mag_db(b, kStandardEqFreqsHz[i], sample_rate_hz);
        }
        resp[i] = static_cast<float>(std::clamp(sum, -15.0, 15.0));
    }
    return resp;
}

betteram::core::DspProfile build_custom_10band_profile(
    const std::array<float, kEqBandCount>& gains_db,
    bool crossfeed_on,
    bool night_mode_on) {
    betteram::core::DspProfile p{};
    p.id = "custom-10band";
    p.name = "Custom 10-Band EQ";
    p.eq_enabled = true;
    p.crossfeed_enabled = crossfeed_on;
    p.iso226_loudness_enabled = night_mode_on;
    p.volume_attenuation_db = night_mode_on ? -18.0 : 0.0;
    p.true_peak_limiter_enabled = true;
    p.ceiling_dbtp = -0.3;

    double max_boost = 0.0;
    double max_abs_gain = 0.0;
    for (std::size_t i = 0; i < kEqBandCount; ++i) {
        const double g = std::clamp(static_cast<double>(gains_db[i]), -12.0, 12.0);
        max_boost = std::max(max_boost, g);
        max_abs_gain = std::max(max_abs_gain, std::abs(g));
        const auto type = (i == 0) ? betteram::core::BiquadType::LowShelf
                        : (i == kEqBandCount - 1) ? betteram::core::BiquadType::HighShelf
                        : betteram::core::BiquadType::Peaking;
        p.bands[i] = betteram::core::EqBandSpec{type, kStandardEqFreqsHz[i], (i == 0 || i == 9) ? 0.71 : 1.41, g};
    }
    if (max_abs_gain < 0.05 && !crossfeed_on && !night_mode_on) {
        p.eq_enabled = false;
        p.true_peak_limiter_enabled = false;
        p.preamp_db = 0.0;
        return p;
    }
    // Automatic anti-clipping headroom preamp so boosting bass +6 dB never clips!
    p.preamp_db = (max_boost > 0.5) ? -(max_boost * 0.85) : 0.0;
    return p;
}

LiveAudioHook::LiveAudioHook(std::filesystem::path data_root, LogCallback on_log)
    : data_root_(std::move(data_root)), on_log_(std::move(on_log)) {}

LiveAudioHook::~LiveAudioHook() {
    uninstall();
}

bool LiveAudioHook::install() {
    if (installed_) return true;
    if (!g_audio.shm.open(data_root_)) {
        if (on_log_) on_log_("[LiveAudioHook] Failed to open audio_live.shm.");
        return false;
    }

    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator))) || !enumerator) {
        if (on_log_) on_log_("[LiveAudioHook] CoCreateInstance(MMDeviceEnumerator) failed.");
        return false;
    }
    ComPtr<IMMDevice> device;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &device)) || !device) {
        if (on_log_) on_log_("[LiveAudioHook] No default audio render endpoint found.");
        return false;
    }
    ComPtr<IAudioClient> dummy_client;
    if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                reinterpret_cast<void**>(dummy_client.GetAddressOf()))) || !dummy_client) {
        if (on_log_) on_log_("[LiveAudioHook] Activate(IAudioClient) failed.");
        return false;
    }
    WAVEFORMATEX* mix_fmt = nullptr;
    if (FAILED(dummy_client->GetMixFormat(&mix_fmt)) || !mix_fmt) {
        if (on_log_) on_log_("[LiveAudioHook] GetMixFormat failed.");
        return false;
    }
    const HRESULT init_hr = dummy_client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 200000, 0, mix_fmt, nullptr);
    const StreamMeta default_meta = parse_waveformat(mix_fmt);
    CoTaskMemFree(mix_fmt);
    if (FAILED(init_hr)) {
        if (on_log_) on_log_("[LiveAudioHook] Dummy IAudioClient::Initialize failed.");
        return false;
    }
    ComPtr<IAudioRenderClient> dummy_render;
    if (FAILED(dummy_client->GetService(__uuidof(IAudioRenderClient),
                                        reinterpret_cast<void**>(dummy_render.GetAddressOf()))) || !dummy_render) {
        if (on_log_) on_log_("[LiveAudioHook] GetService(IAudioRenderClient) failed.");
        return false;
    }

    g_audio.default_stream_meta = default_meta;
    g_audio.dsp.prepare(static_cast<double>(default_meta.sample_rate_hz));
    g_audio.dsp_deck_b.prepare(static_cast<double>(default_meta.sample_rate_hz));
    g_audio.fx_rack.prepare(static_cast<double>(default_meta.sample_rate_hz), 2u);
    g_audio.fx_rack_deck_b.prepare(static_cast<double>(default_meta.sample_rate_hz), 2u);
    g_audio.neural_sing.prepare(default_meta.sample_rate_hz);
    g_audio.loaded_sing_model_mode = 0u;
    g_audio.last_attempted_sing_mode = 0u;
    g_audio.sing_model_load_failed = false;
    g_audio.last_sing_control_poll_ms = 0u;
    g_audio.last_sing_model_inspect_ms = 0u;
    g_audio.neural_sing_was_active = false;
    g_audio.neural_sing_tail_until_tick_ms = 0u;
    g_audio.last_synced_mic_cfg = betteram::win::KaraokeMicConfig{};
    g_audio.last_synced_effects_mask = UINT64_MAX;
    // Pre-allocate fallback capture/echo buffers once off the audio thread (up to 192 kHz)
    // and offload ALL heavy BPM autocorrelation & Chromagram analysis to the 40 ms worker thread!
    const double alloc_rate = std::max<double>(static_cast<double>(default_meta.sample_rate_hz), 192000.0);
    g_audio.dj_automix.prepare(alloc_rate);
    if (std::abs(alloc_rate - static_cast<double>(default_meta.sample_rate_hz)) > 1.0) {
        g_audio.dj_automix.reconfigure_sample_rate_rt(static_cast<double>(default_meta.sample_rate_hz));
    }
    g_audio.dj_automix.set_background_analysis_offload(true);
    g_audio.prepared_rate_hz.store(static_cast<double>(default_meta.sample_rate_hz), std::memory_order_relaxed);
    g_audio.prepared_rate_hz_b.store(static_cast<double>(default_meta.sample_rate_hz), std::memory_order_relaxed);
    if (auto* shm = g_audio.shm.get()) {
        g_audio.last_automix_prebloom_gen = shm->automix_prebloom_gen.load(std::memory_order_acquire);
        g_audio.last_automix_trigger_gen = shm->automix_trigger_gen.load(std::memory_order_acquire);
        g_audio.last_automix_track_b_gen = shm->automix_track_b_ready_gen.load(std::memory_order_acquire);
        g_audio.last_seen_action_seq = shm->pending_action_seq.load(std::memory_order_acquire);
        g_audio.last_enforced_wasapi_init_gen = shm->wasapi_init_gen.load(std::memory_order_acquire);
        g_audio.last_hint_gen = shm->hint_generation.load(std::memory_order_acquire);
        g_audio.last_avcf_plan_gen = shm->avcf_plan_gen.load(std::memory_order_acquire);
        g_audio.last_avcf_mix_now_gen = shm->avcf_mix_now_gen.load(std::memory_order_acquire);
    }

    // Patch concrete AUDIOSES.DLL COM vtables for IAudioClient & IAudioRenderClient!
    g_audio.client_vtbl = *reinterpret_cast<void***>(dummy_client.Get());
    g_audio.render_vtbl = *reinterpret_cast<void***>(dummy_render.Get());

    g_audio.diag_log_path = data_root_ / "logs" / "wasapi-diag.log";
    log_wasapi_diag("=== LiveAudioHook install (PID " + std::to_string(GetCurrentProcessId()) +
                    ", default_mix=" + std::to_string(default_meta.sample_rate_hz) + "Hz " +
                    std::to_string(default_meta.bit_depth) + "b) ===");

    bool ok = true;
    ok &= patch_vtable_slot(g_audio.client_vtbl, 3, reinterpret_cast<void*>(&hooked_initialize),
                            reinterpret_cast<void**>(&g_audio.orig_initialize));
    ok &= patch_vtable_slot(g_audio.client_vtbl, 10, reinterpret_cast<void*>(&hooked_start),
                            reinterpret_cast<void**>(&g_audio.orig_start));
    ok &= patch_vtable_slot(g_audio.client_vtbl, 11, reinterpret_cast<void*>(&hooked_stop),
                            reinterpret_cast<void**>(&g_audio.orig_stop));
    ok &= patch_vtable_slot(g_audio.client_vtbl, 12, reinterpret_cast<void*>(&hooked_reset),
                            reinterpret_cast<void**>(&g_audio.orig_reset));
    ok &= patch_vtable_slot(g_audio.client_vtbl, 14, reinterpret_cast<void*>(&hooked_get_service),
                            reinterpret_cast<void**>(&g_audio.orig_get_service));
    ok &= patch_vtable_slot(g_audio.render_vtbl, 3, reinterpret_cast<void*>(&hooked_get_buffer),
                            reinterpret_cast<void**>(&g_audio.orig_get_buffer));
    ok &= patch_vtable_slot(g_audio.render_vtbl, 4, reinterpret_cast<void*>(&hooked_release_buffer),
                            reinterpret_cast<void**>(&g_audio.orig_release_buffer));

    if (!ok) {
        if (on_log_) on_log_("[LiveAudioHook] Failed to patch WASAPI COM vtables.");
        return false;
    }

    g_audio.hook_active.store(true, std::memory_order_release);
    if (auto* shm = g_audio.shm.get()) {
        shm->engine_attached.store(1u, std::memory_order_release);
        shm->agent_pid.store(GetCurrentProcessId(), std::memory_order_release);
        shm->sample_rate_hz.store(default_meta.sample_rate_hz, std::memory_order_relaxed);
        shm->bit_depth.store(default_meta.bit_depth, std::memory_order_relaxed);
        shm->channels.store(default_meta.channels, std::memory_order_relaxed);
        shm->is_ieee_float.store(default_meta.is_ieee_float ? 1u : 0u, std::memory_order_relaxed);
        const auto mstat = g_audio.sing_model_inspector.inspect_status();
        g_audio.last_voc_ft_ready = mstat.voc_ft_ready;
        g_audio.last_inst_hq_ready = mstat.inst_hq_ready;
        shm->sing_model_voc_ft_ready.store(mstat.voc_ft_ready ? 1u : 0u, std::memory_order_release);
        shm->sing_model_inst_hq_ready.store(mstat.inst_hq_ready ? 1u : 0u, std::memory_order_release);
    }

    installed_ = true;
    if (on_log_) {
        on_log_("[LiveAudioHook] Live WASAPI COM DSP hook installed in AMPLibraryAgent.exe (PID " +
                std::to_string(GetCurrentProcessId()) + ", mix=" +
                std::to_string(default_meta.sample_rate_hz) + " Hz " +
                std::to_string(default_meta.bit_depth) + "-bit).");
    }
    return true;
}

void LiveAudioHook::uninstall() {
    if (!installed_) return;
    g_audio.hook_active.store(false, std::memory_order_release);
    if (g_audio.mixtape_recorder.is_recording()) {
        g_audio.mixtape_recorder.stop();
    }
    g_audio.mixtape_last_requested = false;
    g_audio.mic_studio.stop();
    g_audio.sing_model_inspector.stop();
    if (g_audio.sing_loader_thread.joinable()) {
        g_audio.sing_loader_thread.join();
    }
    g_audio.neural_sing.clear_model();
    g_audio.neural_sing.reset();
    g_audio.rate_bridge.reset_rt();
    g_audio.loaded_sing_model_mode.store(0u, std::memory_order_release);
    g_audio.loading_sing_model_mode.store(0u, std::memory_order_release);
    g_audio.sing_model_load_in_flight.store(false, std::memory_order_release);
    g_audio.neural_sing_was_active = false;
    g_audio.last_synced_mic_cfg = betteram::win::KaraokeMicConfig{};
    if (g_audio.client_vtbl && g_audio.orig_initialize) {
        patch_vtable_slot(g_audio.client_vtbl, 3, reinterpret_cast<void*>(g_audio.orig_initialize), nullptr);
    }
    if (g_audio.client_vtbl && g_audio.orig_start) {
        patch_vtable_slot(g_audio.client_vtbl, 10, reinterpret_cast<void*>(g_audio.orig_start), nullptr);
    }
    if (g_audio.client_vtbl && g_audio.orig_stop) {
        patch_vtable_slot(g_audio.client_vtbl, 11, reinterpret_cast<void*>(g_audio.orig_stop), nullptr);
    }
    if (g_audio.client_vtbl && g_audio.orig_reset) {
        patch_vtable_slot(g_audio.client_vtbl, 12, reinterpret_cast<void*>(g_audio.orig_reset), nullptr);
    }
    if (g_audio.client_vtbl && g_audio.orig_get_service) {
        patch_vtable_slot(g_audio.client_vtbl, 14, reinterpret_cast<void*>(g_audio.orig_get_service), nullptr);
    }
    if (g_audio.render_vtbl && g_audio.orig_get_buffer) {
        patch_vtable_slot(g_audio.render_vtbl, 3, reinterpret_cast<void*>(g_audio.orig_get_buffer), nullptr);
    }
    if (g_audio.render_vtbl && g_audio.orig_release_buffer) {
        patch_vtable_slot(g_audio.render_vtbl, 4, reinterpret_cast<void*>(g_audio.orig_release_buffer), nullptr);
    }
    if (auto* shm = g_audio.shm.get()) {
        shm->mixtape_is_recording.store(0u, std::memory_order_release);
        shm->sing_neural_active.store(0u, std::memory_order_release);
        shm->sing_gpu_directml.store(0u, std::memory_order_release);
        shm->sing_inference_ms.store(0.0f, std::memory_order_relaxed);
        shm->sing_mic_level_db.store(-96.0f, std::memory_order_relaxed);
        shm->sing_pitch_hz.store(0.0f, std::memory_order_relaxed);
        shm->sing_pitch_cents.store(0.0f, std::memory_order_relaxed);
        shm->sing_pitch_note_packed.store(0x00002D2Du, std::memory_order_relaxed);
        shm->engine_attached.store(0u, std::memory_order_release);
    }
    g_audio.shm.close();
    installed_ = false;
}

void LiveAudioHook::sync_controls_from_shm_or_db(
    const std::string& db_preset_id,
    const std::string& db_custom_csv,
    bool night_mode_on,
    std::uint64_t db_effects_mask) {
    auto* shm = g_audio.shm.get();
    if (!shm) return;

    // Off-audio-thread MixtapeRecorder lifecycle & telemetry mirror (file I/O never runs on WASAPI thread!).
    {
        const bool req_rec = (shm->mixtape_record_requested.load(std::memory_order_acquire) != 0u);
        const bool cur_rec = g_audio.mixtape_recorder.is_recording();
        if (req_rec && !cur_rec && !g_audio.mixtape_last_requested) {
            std::uint32_t sr = shm->sample_rate_hz.load(std::memory_order_relaxed);
            if (sr < 8000u || sr > 384000u) {
                sr = g_audio.default_stream_meta.sample_rate_hz ? g_audio.default_stream_meta.sample_rate_hz : 48000u;
            }
            const auto wav_path = betteram::core::MixtapeRecorder::make_timestamped_wav_path();
            std::string err;
            if (g_audio.mixtape_recorder.start(wav_path, sr, 2u, &err)) {
                if (on_log_) {
                    on_log_("[LiveAudioHook] MixtapeRecorder started: " + wav_path.string() +
                            " (" + std::to_string(sr) + " Hz 24-bit stereo WAV).");
                }
            } else {
                shm->mixtape_record_requested.store(0u, std::memory_order_release);
                if (on_log_) {
                    on_log_("[LiveAudioHook] MixtapeRecorder failed to start: " + err);
                }
            }
        } else if (!req_rec && cur_rec) {
            const auto final_st = g_audio.mixtape_recorder.status();
            g_audio.mixtape_recorder.stop();
            if (on_log_) {
                on_log_("[LiveAudioHook] MixtapeRecorder stopped: " + final_st.output_path +
                        " (" + std::to_string(final_st.bytes_written) + " bytes).");
            }
        }
        g_audio.mixtape_last_requested = req_rec;

        if (req_rec || cur_rec) {
            const auto st = g_audio.mixtape_recorder.status();
            shm->mixtape_is_recording.store(st.is_recording ? 1u : 0u, std::memory_order_release);
            shm->mixtape_elapsed_sec.store(static_cast<float>(st.elapsed_sec), std::memory_order_relaxed);
            shm->mixtape_bytes_written.store(st.bytes_written, std::memory_order_relaxed);
        } else {
            shm->mixtape_is_recording.store(0u, std::memory_order_relaxed);
        }
    }

    // Off-audio-thread BetterAM Sing Pro control loop (~10 Hz):
    // 1. Inspect %USERPROFILE%\.betteram\models\ and publish SHM v12 model-ready flags.
    // 2. Load requested ONNX DirectML model on this background thread (NEVER on WASAPI thread!).
    // 3. Sync KaraokeMicStudio WASAPI capture config from SHM v12.
    // 4. Mirror neural inference latency + live YIN sung note/pitch telemetry into SHM v12.
    {
        const std::uint64_t sing_now_ms = GetTickCount64();
        if (g_audio.last_sing_control_poll_ms == 0u ||
            (sing_now_ms - g_audio.last_sing_control_poll_ms) >= 100u) {
            g_audio.last_sing_control_poll_ms = sing_now_ms;

            if (g_audio.last_sing_model_inspect_ms == 0u ||
                (sing_now_ms - g_audio.last_sing_model_inspect_ms) >= 5000u) {
                g_audio.last_sing_model_inspect_ms = sing_now_ms;
                const auto mstat = g_audio.sing_model_inspector.inspect_status();
                if (mstat.voc_ft_ready != g_audio.last_voc_ft_ready ||
                    mstat.inst_hq_ready != g_audio.last_inst_hq_ready) {
                    g_audio.last_voc_ft_ready = mstat.voc_ft_ready;
                    g_audio.last_inst_hq_ready = mstat.inst_hq_ready;
                    g_audio.sing_model_load_failed = false;
                }
                shm->sing_model_voc_ft_ready.store(mstat.voc_ft_ready ? 1u : 0u, std::memory_order_release);
                shm->sing_model_inst_hq_ready.store(mstat.inst_hq_ready ? 1u : 0u, std::memory_order_release);
            }

            // Pre-load the DirectML GPU model asynchronously on a dedicated background thread so:
            // 1. Toggling Karaoke / AI Acapella ON never waits ~500 ms for ONNX cold initialization.
            // 2. sync_controls_from_shm_or_db & sync_avcf_controls are NEVER blocked by model loading!
            const bool sing_on =
                (shm->sing_karaoke_enabled.load(std::memory_order_acquire) != 0u) ||
                (shm->sing_vocal_isolate.load(std::memory_order_acquire) != 0u);
            const std::uint8_t mode_u8 = shm->sing_engine_mode.load(std::memory_order_acquire);
            std::uint8_t desired_load_mode = 0u;
            if (sing_on && (mode_u8 == 1u || mode_u8 == 2u)) {
                desired_load_mode = mode_u8;
            } else if (g_audio.loaded_sing_model_mode.load(std::memory_order_acquire) == 0u &&
                       g_audio.last_voc_ft_ready) {
                // Warm-preload Voc_FT once at startup so first Karaoke click is instant!
                desired_load_mode = 1u;
            }

            if (desired_load_mode != 0u) {
                const bool file_ready = (desired_load_mode == 2u) ? g_audio.last_inst_hq_ready : g_audio.last_voc_ft_ready;
                const std::uint8_t loaded_now = g_audio.loaded_sing_model_mode.load(std::memory_order_acquire);
                const bool in_flight = g_audio.sing_model_load_in_flight.load(std::memory_order_acquire);
                if (!in_flight && g_audio.sing_loader_thread.joinable()) {
                    g_audio.sing_loader_thread.join();
                }
                const bool failed_now = g_audio.sing_model_load_failed.load(std::memory_order_acquire);
                if (file_ready &&
                    !in_flight &&
                    loaded_now != desired_load_mode &&
                    (!failed_now || g_audio.last_attempted_sing_mode != desired_load_mode)) {
                    if (g_audio.sing_loader_thread.joinable()) {
                        g_audio.sing_loader_thread.join();
                    }
                    g_audio.last_attempted_sing_mode = desired_load_mode;
                    g_audio.loading_sing_model_mode.store(desired_load_mode, std::memory_order_release);
                    g_audio.sing_model_load_in_flight.store(true, std::memory_order_release);
                    const auto models_dir = g_audio.sing_model_inspector.models_dir();
                    auto log_cb = on_log_;
                    g_audio.sing_loader_thread = std::thread([desired_load_mode, models_dir, log_cb]() {
                        const auto target_mode = (desired_load_mode == 2u)
                            ? betteram::core::SingEngineMode::NeuralInstHq
                            : betteram::core::SingEngineMode::NeuralVocFt;
                        std::string load_err;
                        if (g_audio.neural_sing.load_model_from_disk(target_mode, models_dir, &load_err)) {
                            g_audio.loaded_sing_model_mode.store(desired_load_mode, std::memory_order_release);
                            g_audio.sing_model_load_failed.store(false, std::memory_order_release);
                            const auto nt_loaded = g_audio.neural_sing.telemetry();
                            if (log_cb) {
                                log_cb("[LiveAudioHook] NeuralSingStream preloaded " + nt_loaded.model_name +
                                       " via " + nt_loaded.provider_name +
                                       (nt_loaded.gpu_directml ? " (DirectML GPU)." : " (CPU)."));
                            }
                        } else {
                            g_audio.sing_model_load_failed.store(true, std::memory_order_release);
                            if (log_cb) {
                                log_cb("[LiveAudioHook] NeuralSingStream load failed (mode=" +
                                       std::to_string(static_cast<int>(desired_load_mode)) + "): " + load_err);
                            }
                        }
                        g_audio.sing_model_load_in_flight.store(false, std::memory_order_release);
                    });
                }
            }

            betteram::win::KaraokeMicConfig mcfg{};
            mcfg.enabled = (shm->sing_mic_enabled.load(std::memory_order_acquire) != 0u);
            const float mg = shm->sing_mic_gain.load(std::memory_order_acquire);
            const float mr = shm->sing_mic_reverb.load(std::memory_order_acquire);
            const float me = shm->sing_mic_echo.load(std::memory_order_acquire);
            mcfg.mic_gain = std::isfinite(mg) ? std::clamp(mg, 0.0f, 2.0f) : 1.0f;
            mcfg.reverb_wet = std::isfinite(mr) ? std::clamp(mr, 0.0f, 1.0f) : 0.35f;
            mcfg.echo_wet = std::isfinite(me) ? std::clamp(me, 0.0f, 0.6f) : 0.15f;
            if (mcfg != g_audio.last_synced_mic_cfg) {
                g_audio.last_synced_mic_cfg = mcfg;
                g_audio.mic_studio.set_config(mcfg);
                if (on_log_) {
                    on_log_("[LiveAudioHook] KaraokeMicStudio config updated (enabled=" +
                            std::string(mcfg.enabled ? "1" : "0") + "): " +
                            g_audio.mic_studio.get_mic_status_text());
                }
            }

            const auto nt = g_audio.neural_sing.telemetry();
            shm->sing_neural_active.store(nt.neural_active ? 1u : 0u, std::memory_order_release);
            shm->sing_gpu_directml.store(nt.gpu_directml ? 1u : 0u, std::memory_order_release);
            shm->sing_inference_ms.store(
                std::isfinite(nt.last_inference_ms) ? nt.last_inference_ms : 0.0f,
                std::memory_order_relaxed);

            const auto pr = g_audio.mic_studio.get_pitch_reading();
            shm->sing_mic_level_db.store(
                std::isfinite(pr.mic_level_db) ? pr.mic_level_db : -96.0f,
                std::memory_order_relaxed);
            shm->sing_pitch_hz.store(
                (pr.active && std::isfinite(pr.frequency_hz)) ? pr.frequency_hz : 0.0f,
                std::memory_order_relaxed);
            shm->sing_pitch_cents.store(
                (pr.active && std::isfinite(pr.cents_offset)) ? pr.cents_offset : 0.0f,
                std::memory_order_relaxed);
            shm->sing_pitch_note_packed.store(
                pr.active ? betteram::win::pack_note_name_u32(pr.note_name) : 0x00002D2Du,
                std::memory_order_relaxed);
        }
    }

    const std::uint64_t gen = shm->control_generation.load(std::memory_order_acquire);
    const bool use_shm_controls = (gen > 0);
    const auto shm_fx_cfg = read_shm_effects_config_lockfree(shm);
    const bool cfg_changed =
        (shm_fx_cfg.sing_karaoke_enabled != g_audio.last_synced_sing_karaoke) ||
        (shm_fx_cfg.sing_vocal_isolate != g_audio.last_synced_sing_isolate) ||
        (shm_fx_cfg.atmos_leveler_enabled != g_audio.last_synced_atmos_leveler) ||
        (std::abs(shm_fx_cfg.sing_vocal_level - g_audio.last_synced_sing_vocal_level) >= 0.005f);

    if (use_shm_controls && gen == g_audio.last_seen_control_gen && !cfg_changed) {
        return;
    }

    std::string preset_id;
    bool use_custom = false;
    bool master_on = false;
    std::uint32_t xf_ovr = 0;
    bool night_on = night_mode_on;
    std::uint64_t raw_effects_mask = db_effects_mask;
    std::array<float, kEqBandCount> custom_gains{};

    if (use_shm_controls) {
        g_audio.last_seen_control_gen = gen;
        master_on = shm->dsp_master_enabled.load(std::memory_order_acquire) != 0;
        use_custom = shm->use_custom_eq.load(std::memory_order_acquire) != 0;
        xf_ovr = shm->crossfeed_override.load(std::memory_order_acquire);
        night_on = shm->night_mode_enabled.load(std::memory_order_acquire) != 0;
        raw_effects_mask = shm->effects_enabled_mask.load(std::memory_order_acquire);
        custom_gains = shm->custom_gains_db;
        char id_buf[65]{};
        std::memcpy(id_buf, shm->requested_preset_id, 64);
        preset_id = id_buf;
    } else {
        preset_id = db_preset_id;
        use_custom = (db_preset_id == "custom-10band");
        master_on = (db_preset_id != "off" && !db_preset_id.empty());
        custom_gains = parse_custom_csv(db_custom_csv);
    }

    // Legacy compatibility: ensure LateNightWhisper bit mirrors night_on when set,
    // and runs cleanly inside PlaybackEffectsRack even when EQ profile is "off"!
    if (night_on) {
        raw_effects_mask |= betteram::core::playback_effect_bit(betteram::core::PlaybackEffectId::LateNightWhisper);
    }

    const std::uint64_t audio_fx_mask = raw_effects_mask & betteram::core::kAudioDspEffectsMask;

    if (cfg_changed) {
        const bool was_cfg_on = g_audio.last_synced_sing_karaoke ||
                                g_audio.last_synced_sing_isolate ||
                                g_audio.last_synced_atmos_leveler;
        const bool is_cfg_on = shm_fx_cfg.sing_karaoke_enabled ||
                               shm_fx_cfg.sing_vocal_isolate ||
                               shm_fx_cfg.atmos_leveler_enabled;
        if (was_cfg_on && !is_cfg_on) {
            g_audio.fx_tail_until_tick_ms.store(GetTickCount64() + 300u, std::memory_order_release);
        }
        g_audio.last_synced_sing_karaoke = shm_fx_cfg.sing_karaoke_enabled;
        g_audio.last_synced_sing_isolate = shm_fx_cfg.sing_vocal_isolate;
        g_audio.last_synced_atmos_leveler = shm_fx_cfg.atmos_leveler_enabled;
        g_audio.last_synced_sing_vocal_level = shm_fx_cfg.sing_vocal_level;
        g_audio.fx_rack.set_config(shm_fx_cfg);
        g_audio.fx_rack_deck_b.set_config(shm_fx_cfg);
    }

    if (audio_fx_mask != g_audio.last_synced_effects_mask || cfg_changed) {
        if (g_audio.last_synced_effects_mask != UINT64_MAX &&
            g_audio.last_synced_effects_mask != 0ULL &&
            audio_fx_mask == 0ULL) {
            g_audio.fx_tail_until_tick_ms.store(GetTickCount64() + 1500u, std::memory_order_release);
        }
        g_audio.last_synced_effects_mask = audio_fx_mask;
        g_audio.active_effects_mask.store(audio_fx_mask, std::memory_order_release);
        g_audio.fx_rack.set_enabled_mask(audio_fx_mask);
        g_audio.fx_rack_deck_b.set_enabled_mask(audio_fx_mask);

        const std::uint64_t engine_a_bits =
            audio_fx_mask & ((1ULL << betteram::core::kAudioDspEffectCount) - 1ULL);
        const auto studio_fx_count =
            ((shm_fx_cfg.sing_karaoke_enabled || shm_fx_cfg.sing_vocal_isolate) ? 1u : 0u) +
            (shm_fx_cfg.atmos_leveler_enabled ? 1u : 0u);
        const auto fx_count = static_cast<std::uint32_t>(std::popcount(engine_a_bits)) + studio_fx_count;
        shm->active_dsp_fx_count.store(fx_count, std::memory_order_release);

        if (on_log_) {
            std::ostringstream oss;
            oss << "[LiveAudioHook] PlaybackEffectsRack mask=0x" << std::hex << audio_fx_mask
                << std::dec << " (active_audio_fx=" << fx_count
                << ", sing_karaoke=" << (shm_fx_cfg.sing_karaoke_enabled ? 1 : 0)
                << ", sing_isolate=" << (shm_fx_cfg.sing_vocal_isolate ? 1 : 0)
                << ", vocal_lvl=" << std::fixed << std::setprecision(2) << shm_fx_cfg.sing_vocal_level
                << ", atmos_lvl=" << (shm_fx_cfg.atmos_leveler_enabled ? 1 : 0) << ").";
            on_log_(oss.str());
        }
    }

    std::string sig = (master_on ? "1" : "0") + std::string("|") +
                      (use_custom ? "C" : "P") + "|" + preset_id + "|" +
                      std::to_string(xf_ovr) + "|";
    if (use_custom) {
        for (float g : custom_gains) {
            sig += std::to_string(static_cast<int>(std::lround(g * 10.0f))) + ",";
        }
    }
    if (sig == g_audio.last_applied_signature) {
        return;
    }
    g_audio.last_applied_signature = sig;

    if (!master_on || (!use_custom && (preset_id.empty() || preset_id == "off"))) {
        g_audio.dsp_bypass.store(true, std::memory_order_release);
        shm->active_preamp_db = 0.0f;
        shm->applied_eq_db.fill(0.0f);
        copy_cstr(shm->active_profile_name, sizeof(shm->active_profile_name), "Bypass (Flat)");
        if (on_log_) on_log_("[LiveAudioHook] DSP set to Bypass (Flat).");
        return;
    }

    betteram::core::DspProfile prof{};
    if (use_custom) {
        prof = build_custom_10band_profile(custom_gains, xf_ovr == 2u, false);
    } else {
        bool found = false;
        for (const auto& p : betteram::core::builtin_autoeq_profiles()) {
            if (p.id == preset_id) {
                prof = p;
                found = true;
                break;
            }
        }
        if (!found) {
            g_audio.dsp_bypass.store(true, std::memory_order_release);
            return;
        }
        if (xf_ovr == 1u) prof.crossfeed_enabled = false;
        if (xf_ovr == 2u) prof.crossfeed_enabled = true;
    }

    const bool effectively_transparent =
        !prof.eq_enabled && !prof.crossfeed_enabled && !prof.iso226_loudness_enabled &&
        !prof.atmos_leveler_enabled && !prof.true_peak_limiter_enabled &&
        std::abs(prof.preamp_db) < 1e-4;

    if (effectively_transparent) {
        g_audio.dsp.stage_profile(prof);
        g_audio.dsp_deck_b.stage_profile(prof);
        g_audio.dsp_bypass.store(true, std::memory_order_release);
        shm->applied_eq_db.fill(0.0f);
        shm->active_preamp_db = 0.0f;
        copy_cstr(shm->active_profile_name, sizeof(shm->active_profile_name), prof.name.c_str());
        if (on_log_) {
            on_log_("[LiveAudioHook] Live DSP staged: '" + prof.name + "' (100% bit-transparent bypass).");
        }
        return;
    }

    g_audio.dsp.stage_profile(prof);
    g_audio.dsp_deck_b.stage_profile(prof);
    g_audio.dsp_bypass.store(false, std::memory_order_release);

    const double fs = std::max(44100.0, g_audio.prepared_rate_hz.load(std::memory_order_relaxed));
    shm->applied_eq_db = compute_profile_10band_response_db(prof, fs);
    shm->active_preamp_db = static_cast<float>(prof.preamp_db);
    copy_cstr(shm->active_profile_name, sizeof(shm->active_profile_name), prof.name.c_str());

    if (on_log_) {
        on_log_("[LiveAudioHook] Live DSP staged: '" + prof.name + "' (eq=" +
                (prof.eq_enabled ? "ON" : "OFF") + ", preamp=" +
                std::to_string(static_cast<int>(std::lround(prof.preamp_db * 10.0)) / 10.0) +
                " dB, crossfeed=" + (prof.crossfeed_enabled ? "ON" : "OFF") + ").");
    }
}

void LiveAudioHook::sync_avcf_controls(AvcfOverlapController& avcf, bool db_automix_enabled) {
    // 1. Drain deferred dual-stream diagnostic logs off the real-time audio thread.
    if (g_audio.diag_dual_begin_pending.exchange(false, std::memory_order_acq_rel)) {
        std::ostringstream oss;
        oss << "Dual WASAPI streams BEGIN active=" << g_audio.diag_dual_begin_active.load(std::memory_order_relaxed)
            << " deckA=" << g_audio.diag_dual_begin_a.load(std::memory_order_relaxed)
            << " deckB=" << g_audio.diag_dual_begin_b.load(std::memory_order_relaxed);
        log_wasapi_diag(oss.str());
    }
    if (g_audio.diag_dual_end_pending.exchange(false, std::memory_order_acq_rel)) {
        std::ostringstream oss;
        oss << "Dual WASAPI streams END active=" << g_audio.diag_dual_end_active.load(std::memory_order_relaxed)
            << " overlap_ms=" << g_audio.diag_dual_end_ms.load(std::memory_order_relaxed);
        log_wasapi_diag(oss.str());
    }

    // 2. Run heavy BPM autocorrelation + 36-bin Goertzel Chromagram key detection OFF the audio thread!
    g_audio.dj_automix.poll_background_analysis();

    auto* shm = g_audio.shm.get();
    const bool use_shm_ctrl = shm && (shm->control_generation.load(std::memory_order_acquire) > 0u);
    const bool shm_automix = shm && (shm->automix_enabled.load(std::memory_order_acquire) != 0u);
    const bool automix_on = use_shm_ctrl ? shm_automix : (db_automix_enabled || shm_automix);
    avcf.set_force_overlap_option(automix_on);

    if (!shm) return;

    // Apply Dolby Atmos multichannel audio strategy (0=Native, 1=PreferStereo for full stereo DSP, 2=SkipAtmos).
    const std::uint32_t atmos_mode = shm->automix_atmos_mode.load(std::memory_order_acquire);
    avcf.set_multichannel_prefer_stereo(automix_on && atmos_mode == 1u);

    // Helper: push latest SHM v6 BetterAM AutoMix transition parameters into AvcfOverlapController.
    auto push_shm_transition_params = [&]() {
        AvcfTapTransitionParams p{};
        std::uint32_t arch = shm->avcf_transition_archetype.load(std::memory_order_acquire);
        if (arch == 0u || arch > 6u) {
            const std::uint32_t st = shm->automix_style.load(std::memory_order_acquire);
            arch = (st == 1u) ? 1u : (st == 2u) ? 3u : (st == 3u) ? 6u : (st == 4u) ? 2u : (st == 5u) ? 4u : 1u;
        }
        p.archetype = arch;
        const float bsp = shm->avcf_bass_swap_point.load(std::memory_order_relaxed);
        p.bass_swap_point = (std::isfinite(bsp) && bsp >= 0.35f && bsp <= 0.65f) ? static_cast<double>(bsp) : 0.50;
        const float bp = shm->avcf_beat_period_sec.load(std::memory_order_relaxed);
        p.beat_period_sec = (std::isfinite(bp) && bp >= 0.25f && bp <= 1.25f) ? static_cast<double>(bp) : 0.50;
        const float tr = shm->avcf_requested_tempo_ratio.load(std::memory_order_relaxed);
        p.target_tempo_ratio = (std::isfinite(tr) && tr >= 0.92f && tr <= 1.08f) ? static_cast<double>(tr) : 1.0;
        const float st_nudge = shm->avcf_pitch_semitones.load(std::memory_order_relaxed);
        p.semitone_nudge = std::isfinite(st_nudge) ? std::clamp(st_nudge, -1.0f, 1.0f) : 0.0f;
        const float lj = shm->avcf_loudness_jump_db.load(std::memory_order_relaxed);
        p.loudness_jump_db = std::isfinite(lj) ? std::clamp(lj, -24.0f, 24.0f) : 0.0f;
        const float vc = shm->avcf_vocal_carve_depth_db.load(std::memory_order_relaxed);
        p.vocal_carve_depth_db = std::isfinite(vc) ? std::clamp(vc, -12.0f, 0.0f) : -3.5f;
        p.enable_harmonic_key_lock = (shm->automix_harmonic_key_lock.load(std::memory_order_acquire) != 0u);
        p.enable_spatial_handoff = (shm->automix_spatial_handoff.load(std::memory_order_acquire) != 0u);
        p.beat_quantized_mix_now = (shm->automix_beat_quantized_mix_now.load(std::memory_order_acquire) != 0u);
        const float atrim = shm->avcf_atmos_gain_trim_db.load(std::memory_order_relaxed);
        p.atmos_gain_trim_db = std::isfinite(atrim) ? std::clamp(atrim, -10.0f, 7.0f) : 0.0f;
        avcf.set_transition_params(p);
    };

    auto sync_avcf_rt_flags = [&]() {
        g_audio.isolated_taps_handling_overlap.store(
            avcf.are_isolated_taps_handling_overlap(), std::memory_order_release);
        if (avcf.is_in_prearm_deglitch_window() ||
            g_audio.native_overlap_active.load(std::memory_order_acquire)) {
            g_audio.prearm_deglitch_until_tick_ms.store(GetTickCount64() + 400u, std::memory_order_release);
        } else {
            g_audio.prearm_deglitch_until_tick_ms.store(0u, std::memory_order_release);
            const std::uint64_t total_rep = g_audio.prearm_deglitcher.total_repairs.load(std::memory_order_relaxed);
            if (total_rep > g_audio.last_logged_deglitch_repairs) {
                const std::uint64_t delta = total_rep - g_audio.last_logged_deglitch_repairs;
                g_audio.last_logged_deglitch_repairs = total_rep;
                const std::uint64_t corr = g_audio.prearm_deglitcher.total_corrupt_repairs.load(std::memory_order_relaxed);
                const std::uint64_t brst = g_audio.prearm_deglitcher.total_burst_repairs.load(std::memory_order_relaxed);
                log_wasapi_diag("PreArmSincDeglitcher window complete: repaired=" + std::to_string(delta) +
                                " total=" + std::to_string(total_rep) +
                                " corrupt_total=" + std::to_string(corr) +
                                " burst_total=" + std::to_string(brst));
            }
        }
    };

    push_shm_transition_params();

    // Publish off-thread BPM, Camelot Key, Energy, and key string label cleanly from the worker thread.
    {
        const auto dj = g_audio.dj_automix.telemetry();
        shm->live_bpm.store(dj.estimated_bpm, std::memory_order_relaxed);
        shm->live_bpm_confidence.store(dj.bpm_confidence, std::memory_order_relaxed);
        shm->live_key_confidence.store(dj.key.confidence, std::memory_order_relaxed);
        shm->live_camelot_num.store(dj.key.camelot_number, std::memory_order_relaxed);
        shm->live_camelot_is_major.store(dj.key.is_minor ? 0u : 1u, std::memory_order_relaxed);
        shm->rolling_energy_rms.store(dj.rolling_energy_rms, std::memory_order_relaxed);
        shm->short_energy_rms.store(dj.short_energy_rms, std::memory_order_relaxed);
        shm->vocal_activity.store(dj.vocal_activity, std::memory_order_relaxed);
        if (dj.key.confidence > 0.18f) {
            const std::string klbl = betteram::core::format_dj_key(dj.key);
            copy_cstr(shm->live_key_label, sizeof(shm->live_key_label), klbl.c_str());
        }
    }

    const bool has_qp = avcf.has_active_queue_player();
    const auto snap = avcf.snapshot();
    // Keep avcf_native_overlap_active = 1 whenever native AVFoundationCF hooks are installed & capable,
    // even across brief AVCFQueuePlayerRemoveAllItems queue resets, so SilentStartFix never misfires
    // the legacy single-stream fallback DJ AutoMix path (which attenuates Track B and can jump loud!).
    const bool native_avcf_ready = has_qp || (snap.installed && snap.patched_iat_count > 0u);
    shm->avcf_native_overlap_active.store(native_avcf_ready ? 1u : 0u, std::memory_order_release);
    shm->avcf_readback_advance_sec.store(static_cast<float>(snap.last_advance_time_sec), std::memory_order_relaxed);

    // Poll native FigPlayerOverlap active progress FIRST so active_overlap_start_tick_ms is up to date
    // before plan_gen / retry runs (prevents overwriting itemB's active fade-in AudioMix on transition tick!).
    float native_p = 0.0f;
    const bool native_ov_now = has_qp && avcf.poll_native_overlap_progress(native_p);
    g_audio.native_overlap_progress.store(native_p, std::memory_order_relaxed);
    g_audio.native_overlap_active.store(native_ov_now, std::memory_order_release);
    sync_avcf_rt_flags();
    const bool dual_wasapi_now = shm->dual_wasapi_streams_active.load(std::memory_order_acquire) >= 2u;
    shm->avcf_overlap_in_progress.store((native_ov_now || dual_wasapi_now) ? 1u : 0u, std::memory_order_relaxed);

    // Apply incoming AutoMix plan (dynamic advanceTime + Track B cue-in + TapTransitionDsp config).
    const std::uint64_t plan_gen = shm->avcf_plan_gen.load(std::memory_order_acquire);
    if (plan_gen != g_audio.last_avcf_plan_gen) {
        g_audio.last_avcf_plan_gen = plan_gen;
        push_shm_transition_params();
        const float req_adv = std::clamp(shm->avcf_requested_advance_sec.load(std::memory_order_acquire), 0.0f, 24.0f);
        const float req_cue = std::clamp(shm->avcf_requested_cue_in_sec.load(std::memory_order_acquire), 0.0f, 15.0f);
        const float req_tempo = shm->avcf_requested_tempo_ratio.load(std::memory_order_acquire);
        const std::uint32_t cur_style = shm->automix_style.load(std::memory_order_acquire);
        const bool explicit_reapply =
            (g_audio.last_applied_avcf_style != 0xFFFFFFFFu && cur_style != g_audio.last_applied_avcf_style) ||
            (automix_on != g_audio.last_applied_avcf_enabled);
        g_audio.last_applied_avcf_style = cur_style;
        g_audio.last_applied_avcf_enabled = automix_on;

        g_audio.pending_overlap_tempo_ratio =
            (std::isfinite(req_tempo) && req_tempo >= 0.92f && req_tempo <= 1.08f) ? req_tempo : 1.0f;
        g_audio.pending_cue_in_sec = req_cue;

        if (has_qp) {
            const bool applied = avcf.set_next_overlap_seconds(
                static_cast<double>(req_adv), static_cast<double>(req_cue), explicit_reapply);
            sync_avcf_rt_flags();
            g_audio.has_pending_overlap_retry = (!applied && req_adv > 0.05f);
            g_audio.pending_retry_advance_sec = req_adv;
            g_audio.pending_retry_force_reapply = explicit_reapply;
            const auto updated = avcf.snapshot();
            shm->avcf_readback_advance_sec.store(
                static_cast<float>(updated.last_advance_time_sec), std::memory_order_relaxed);
        }
    } else if (has_qp && g_audio.has_pending_overlap_retry) {
        // Retry once itemA's duration/asset track finishes loading or once an active overlap finishes.
        if (avcf.set_next_overlap_seconds(
                static_cast<double>(g_audio.pending_retry_advance_sec),
                static_cast<double>(g_audio.pending_cue_in_sec),
                g_audio.pending_retry_force_reapply)) {
            sync_avcf_rt_flags();
            g_audio.has_pending_overlap_retry = false;
            g_audio.pending_retry_force_reapply = false;
            const auto updated = avcf.snapshot();
            shm->avcf_readback_advance_sec.store(
                static_cast<float>(updated.last_advance_time_sec), std::memory_order_relaxed);
        }
    }

    // Apply instant native "Mix Now" trigger with isolated TapTransitionDsp + pre-arm de-glitcher.
    const std::uint64_t mix_now_gen = shm->avcf_mix_now_gen.load(std::memory_order_acquire);
    if (mix_now_gen != g_audio.last_avcf_mix_now_gen) {
        g_audio.last_avcf_mix_now_gen = mix_now_gen;
        g_audio.has_pending_overlap_retry = false;
        if (has_qp) {
            push_shm_transition_params();
            float blend_s = shm->planned_advance_sec.load(std::memory_order_acquire);
            if (blend_s < 2.0f) {
                blend_s = shm->automix_blend_seconds.load(std::memory_order_acquire);
            }
            blend_s = std::clamp(blend_s, 2.0f, 24.0f);
            const bool beat_quant = shm->automix_beat_quantized_mix_now.load(std::memory_order_acquire) != 0u;
            const double req_lead = beat_quant
                ? static_cast<double>(shm->avcf_mix_now_lead_sec.load(std::memory_order_acquire))
                : 0.0;
            // Pre-enable de-glitcher window BEFORE trigger_mix_now sets advanceTime (zero race on first packet!).
            g_audio.prearm_deglitch_until_tick_ms.store(GetTickCount64() + 3000u, std::memory_order_release);
            static_cast<void>(avcf.trigger_mix_now(
                static_cast<double>(blend_s), static_cast<double>(g_audio.pending_cue_in_sec), req_lead));
            sync_avcf_rt_flags();
            const auto updated = avcf.snapshot();
            shm->avcf_readback_advance_sec.store(
                static_cast<float>(updated.last_advance_time_sec), std::memory_order_relaxed);
        }
    }

    // Safe AVCFQueuePlayer playback-rate controller (supports Slowed+Reverb, Nightcore, Vaporwave,
    // and 0.90x / 0.95x / 1.10x / 1.25x speed presets).
    // CRITICAL SAFETY INVARIANTS:
    //  1. NEVER call AVCFPlayerSetRate while native FigPlayerOverlap or dual WASAPI streams are active
    //     (CoreMedia!playeroverlap_SetRateCommon cancels outroItem on any SetRate call).
    //  2. NEVER call AVCFPlayerSetRate while paused/stopped (cur_rate <= 0.01f) to avoid auto-unpausing.
    const std::uint64_t now_ms = GetTickCount64();
    if (has_qp) {
        const bool overlap_busy = native_ov_now || dual_wasapi_now || avcf.is_in_prearm_deglitch_window();
        float desired_rate = shm->requested_playback_rate.load(std::memory_order_acquire);
        if (!std::isfinite(desired_rate) || desired_rate <= 0.1f) {
            desired_rate = 1.0f;
        }
        if (std::abs(desired_rate - 1.0f) < 0.005f) {
            const float mask_rate = betteram::core::resolve_playback_rate_override(
                shm->effects_enabled_mask.load(std::memory_order_acquire));
            if (std::abs(mask_rate - 1.0f) >= 0.005f) {
                desired_rate = mask_rate;
            }
        }
        desired_rate = std::clamp(desired_rate, 0.75f, 1.50f);
        if (std::abs(desired_rate - 1.0f) < 0.005f) {
            desired_rate = 1.0f;
        }

        // Throttle CoreMedia playback clock + rate polling so we never contend with CoreMedia's
        // internal FigPlayer lock at 66 Hz: 33 ms (30 Hz) when live synced lyrics are open,
        // 200 ms (5 Hz) during normal playback, or immediately whenever a rate change is requested.
        const bool lyrics_live_active =
            (shm->desktop_lyrics_enabled.load(std::memory_order_relaxed) != 0u) ||
            (shm->visualizer_enabled.load(std::memory_order_relaxed) != 0u &&
             shm->visualizer_mode.load(std::memory_order_relaxed) == 3u);
        const std::uint64_t clock_period_ms = lyrics_live_active ? 33u : 200u;
        const bool rate_change_needed =
            (desired_rate != 1.0f && std::abs(g_audio.cached_avcf_rate - desired_rate) >= 0.008f) ||
            (desired_rate == 1.0f && (g_audio.avcf_rate_modified || std::abs(g_audio.cached_avcf_rate - 1.0f) >= 0.008f));
        const bool clock_due =
            rate_change_needed ||
            g_audio.last_clock_poll_ms == 0u ||
            now_ms < g_audio.last_clock_poll_ms ||
            (now_ms - g_audio.last_clock_poll_ms) >= clock_period_ms;

        if (clock_due) {
            g_audio.last_clock_poll_ms = now_ms;
            double hw_pos = 0.0;
            double hw_dur = 0.0;
            float cur_rate = g_audio.cached_avcf_rate;
            if (avcf.read_live_playback_clock(hw_pos, hw_dur, cur_rate)) {
                publish_avcf_clock(shm, hw_pos, hw_dur, cur_rate);
            } else {
                cur_rate = avcf.get_player_rate();
            }

            if (!overlap_busy && std::isfinite(cur_rate) && cur_rate > 0.01f) {
                if (desired_rate != 1.0f) {
                    if (std::abs(cur_rate - desired_rate) >= 0.008f) {
                        // Arm diffused ambient wash bridge BEFORE CoreMedia flushes its rate-change audio queue!
                        g_audio.rate_bridge.arm(GetTickCount64(), 650u);
                        if (avcf.set_player_rate(desired_rate)) {
                            g_audio.avcf_rate_modified = true;
                            cur_rate = desired_rate;
                        }
                    } else {
                        g_audio.avcf_rate_modified = true;
                    }
                } else if (g_audio.avcf_rate_modified || std::abs(cur_rate - 1.0f) >= 0.008f) {
                    g_audio.rate_bridge.arm(GetTickCount64(), 650u);
                    if (avcf.set_player_rate(1.0f)) {
                        g_audio.avcf_rate_modified = false;
                        cur_rate = 1.0f;
                    }
                }
            }
            if (std::isfinite(cur_rate) && cur_rate >= 0.0f) {
                g_audio.cached_avcf_rate = cur_rate;
                shm->applied_playback_rate.store(cur_rate, std::memory_order_release);
            }
        }
    } else {
        g_audio.cached_avcf_rate = 1.0f;
        shm->applied_playback_rate.store(1.0f, std::memory_order_release);
    }

    // Layer 2 In-Process Dual-Point Silent-Start Oracle (authoritative inside AMPLibraryAgent.exe):
    // Compares CoreMedia AudioTap decoded PCM (Point A) against WASAPI ReleaseBuffer output (Point B)
    // with zero IPC lag, strict item_ever_audible latching, and zero-seek Attempt 1 recovery!
    if (has_qp) {
        const auto st = avcf.silent_start_telemetry();
        betteram::core::SilentStartOracleInput oin{};
        oin.now_ms = now_ms;
        oin.lead_item_gen = st.lead_item_gen;
        oin.lead_item_insert_tick_ms = st.lead_item_insert_tick_ms;
        oin.tap_prepare_tick_ms = st.tap_prepare_tick_ms;
        oin.tap_first_process_tick_ms = st.tap_first_process_tick_ms;
        oin.tap_last_audible_tick_ms = st.tap_last_audible_tick_ms;
        oin.tap_last_peak = st.tap_last_peak;
        oin.wasapi_last_nonzero_tick_ms = g_audio.last_nonzero_wasapi_pcm_tick_ms.load(std::memory_order_acquire);
        oin.wasapi_stream_active = (shm->wasapi_stream_active.load(std::memory_order_acquire) != 0u);
        oin.overlap_active = st.overlap_active || g_audio.native_overlap_active.load(std::memory_order_acquire);
        oin.player_rate = st.player_rate;

        if (!g_audio.silent_start_oracle.item_ever_audible() &&
            st.lead_item_gen > 0u && st.lead_item_insert_tick_ms > 0u &&
            st.tap_first_process_tick_ms < st.lead_item_insert_tick_ms) {
            double c_pos = 0.0;
            double c_dur = 0.0;
            float c_rate = 0.0f;
            if (avcf.read_live_playback_clock(c_pos, c_dur, c_rate)) {
                oin.player_clock_valid = true;
                oin.player_pos_sec = c_pos;
                oin.player_rate = c_rate;
            }
        }

        const auto decision = g_audio.silent_start_oracle.evaluate(oin);
        if (decision.latched_audible_now) {
            avcf.notify_lead_item_audible();
        } else if (decision.action != betteram::core::SilentStartAction::None) {
            // Final atomic race guard right before SetRate(0): abort with 0 ms cut if audio just arrived!
            const std::uint64_t latest_nz =
                g_audio.last_nonzero_wasapi_pcm_tick_ms.load(std::memory_order_acquire);
            if (!g_audio.silent_start_oracle.confirm_still_silent(latest_nz)) {
                avcf.notify_lead_item_audible();
            } else {
                const bool allow_seek = (decision.action == betteram::core::SilentStartAction::SeekFallbackWakeup);
                const std::uint64_t since_ins = (now_ms >= st.lead_item_insert_tick_ms)
                    ? (now_ms - st.lead_item_insert_tick_ms) : 0u;
                const std::uint64_t since_tap = (st.tap_first_process_tick_ms >= st.lead_item_insert_tick_ms &&
                                                 now_ms >= st.tap_first_process_tick_ms)
                    ? (now_ms - st.tap_first_process_tick_ms) : 0u;
                const std::uint64_t last_sil =
                    g_audio.last_silent_wasapi_flag_tick_ms.load(std::memory_order_acquire);
                const bool saw_sil_flag = (last_sil >= st.lead_item_insert_tick_ms);
                try {
                    std::ostringstream oss;
                    oss << "SILENT_GATE_ORACLE_TRIGGER gen=" << st.lead_item_gen
                        << " attempt=" << decision.attempt_number
                        << " reason=" << (decision.reason == betteram::core::SilentStartReason::TapVsWasapiGate
                                              ? "tap_vs_wasapi" : "clock_stalled")
                        << " tap_peak=" << std::fixed << std::setprecision(4) << st.tap_last_peak
                        << " since_insert_ms=" << since_ins
                        << " since_tap_ms=" << since_tap
                        << " cur_pos_s=" << std::setprecision(2) << oin.player_pos_sec
                        << " wasapi_active=" << (oin.wasapi_stream_active ? "1" : "0")
                        << " wasapi_silent_flag=" << (saw_sil_flag ? "1" : "0");
                    avcf.log_probe_line(oss.str());
                } catch (...) {}

                if (avcf.wakeup_silent_start(0.0, allow_seek)) {
                    shm->in_process_silent_rescues.fetch_add(1u, std::memory_order_relaxed);
                    g_audio.pending_volume_reassert_at_ms = now_ms + 280u;
                }
            }
        }
    }

    // Handle one-shot direct CoreMedia actions from AppleMusic.exe (code 101 = guarded external fallback).
    const std::uint32_t act_seq = shm->pending_action_seq.load(std::memory_order_acquire);
    if (act_seq != g_audio.last_seen_action_seq) {
        g_audio.last_seen_action_seq = act_seq;
        const std::uint32_t act_code = shm->pending_action_code.load(std::memory_order_acquire);
        if (act_code == 101u && has_qp) {
            const std::uint64_t latest_nz =
                g_audio.last_nonzero_wasapi_pcm_tick_ms.load(std::memory_order_acquire);
            if (g_audio.silent_start_oracle.confirm_still_silent(latest_nz)) {
                static_cast<void>(avcf.wakeup_silent_start(0.0, /*allow_seek=*/false));
                g_audio.pending_volume_reassert_at_ms = now_ms + 280u;
            }
        }
    }

    // Re-enforce Apple Music's in-app AVCFPlayer volume whenever a fresh WASAPI IAudioClient starts
    // or a track/overlap finishes (fixes Windows Apple Music randomly blasting the next song at 100%).
    const std::uint64_t cur_init_gen = shm->wasapi_init_gen.load(std::memory_order_acquire);
    const bool init_changed = (cur_init_gen != g_audio.last_enforced_wasapi_init_gen);
    if (init_changed) {
        g_audio.last_enforced_wasapi_init_gen = cur_init_gen;
    }
    const bool avcf_vol_req = avcf.consume_volume_reassert_request();
    if (has_qp && (init_changed || avcf_vol_req)) {
        static_cast<void>(avcf.enforce_player_volume(true));
        g_audio.pending_volume_reassert_at_ms = now_ms + 280u;
    } else if (has_qp && g_audio.pending_volume_reassert_at_ms > 0u && now_ms >= g_audio.pending_volume_reassert_at_ms) {
        g_audio.pending_volume_reassert_at_ms = 0u;
        static_cast<void>(avcf.enforce_player_volume(true));
    }

    // Event-driven Track A + Up Next (Track B) Apple metadata & Atmos telemetry publish:
    // ONLY walk CoreMedia's FigAsset metadata dictionaries on queue/hook events (or retry every 3 s
    // if metadata wasn't ready yet), NEVER every 400 ms throughout an entire song!
    const bool hook_changed = (snap.hook_event_count != g_audio.last_avcf_hook_events);
    if (hook_changed) {
        g_audio.meta_a_populated = false;
        g_audio.meta_b_populated = false;
    }
    const bool meta_retry_due =
        (!g_audio.meta_a_populated || (!g_audio.meta_b_populated && snap.queue_depth >= 2u)) &&
        (g_audio.last_up_next_poll_ms == 0u || now_ms < g_audio.last_up_next_poll_ms ||
         (now_ms - g_audio.last_up_next_poll_ms) >= 3000u);
    if (has_qp && (hook_changed || meta_retry_due)) {
        g_audio.last_avcf_hook_events = snap.hook_event_count;
        g_audio.last_up_next_poll_ms = now_ms;

        const auto meta_a = avcf.copy_track_metadata(0);
        g_audio.meta_a_populated = meta_a.valid;
        if (meta_a.valid) {
            shm->track_a_is_atmos.store(meta_a.is_atmos ? 1u : 0u, std::memory_order_relaxed);
            shm->track_a_tap_channels.store(meta_a.channels, std::memory_order_relaxed);
            shm->track_a_soundcheck_lufs.store(static_cast<float>(meta_a.soundcheck_lufs), std::memory_order_relaxed);
            shm->track_a_meta_bpm.store(static_cast<float>(meta_a.meta_bpm), std::memory_order_relaxed);
            shm->track_a_meta_track_num.store(meta_a.track_number, std::memory_order_relaxed);
            copy_cstr(shm->track_a_genre, sizeof(shm->track_a_genre), meta_a.genre.c_str());
        } else {
            shm->track_a_is_atmos.store(0u, std::memory_order_relaxed);
            shm->track_a_tap_channels.store(0u, std::memory_order_relaxed);
            shm->track_a_soundcheck_lufs.store(-70.0f, std::memory_order_relaxed);
            shm->track_a_meta_bpm.store(0.0f, std::memory_order_relaxed);
            shm->track_a_meta_track_num.store(0u, std::memory_order_relaxed);
            copy_cstr(shm->track_a_genre, sizeof(shm->track_a_genre), "");
        }

        const auto meta_b = avcf.copy_track_metadata(1);
        g_audio.meta_b_populated = meta_b.valid;
        if (meta_b.valid) {
            copy_cstr(shm->up_next_title, sizeof(shm->up_next_title), meta_b.title.c_str());
            copy_cstr(shm->up_next_artist, sizeof(shm->up_next_artist), meta_b.artist.c_str());
            copy_cstr(shm->up_next_album, sizeof(shm->up_next_album), meta_b.album.c_str());
            shm->up_next_duration_sec.store(static_cast<float>(meta_b.duration_sec), std::memory_order_relaxed);
            shm->track_b_is_atmos.store(meta_b.is_atmos ? 1u : 0u, std::memory_order_relaxed);
            shm->track_b_tap_channels.store(meta_b.channels, std::memory_order_relaxed);
            shm->track_b_soundcheck_lufs.store(static_cast<float>(meta_b.soundcheck_lufs), std::memory_order_relaxed);
            shm->track_b_meta_bpm.store(static_cast<float>(meta_b.meta_bpm), std::memory_order_relaxed);
            shm->track_b_meta_track_num.store(meta_b.track_number, std::memory_order_relaxed);
            copy_cstr(shm->track_b_genre, sizeof(shm->track_b_genre), meta_b.genre.c_str());
            copy_cstr(shm->track_b_local_path, sizeof(shm->track_b_local_path), meta_b.local_file_path.c_str());
        } else if (snap.queue_depth < 2u) {
            copy_cstr(shm->up_next_title, sizeof(shm->up_next_title), "");
            copy_cstr(shm->up_next_artist, sizeof(shm->up_next_artist), "");
            copy_cstr(shm->up_next_album, sizeof(shm->up_next_album), "");
            shm->up_next_duration_sec.store(0.0f, std::memory_order_relaxed);
            shm->track_b_is_atmos.store(0u, std::memory_order_relaxed);
            shm->track_b_tap_channels.store(0u, std::memory_order_relaxed);
            shm->track_b_soundcheck_lufs.store(-70.0f, std::memory_order_relaxed);
            shm->track_b_meta_bpm.store(0.0f, std::memory_order_relaxed);
            shm->track_b_meta_track_num.store(0u, std::memory_order_relaxed);
            copy_cstr(shm->track_b_genre, sizeof(shm->track_b_genre), "");
            copy_cstr(shm->track_b_local_path, sizeof(shm->track_b_local_path), "");
        }
    }
}

void LiveAudioHook::restore_player_rate_if_modified(AvcfOverlapController& avcf) {
    if (!g_audio.avcf_rate_modified || !avcf.has_active_queue_player()) {
        g_audio.avcf_rate_modified = false;
        return;
    }
    const float cur_rate = avcf.get_player_rate();
    if (std::isfinite(cur_rate) && cur_rate > 0.01f && std::abs(cur_rate - 1.0f) >= 0.008f) {
        static_cast<void>(avcf.set_player_rate(1.0f));
    }
    g_audio.avcf_rate_modified = false;
    if (auto* shm = g_audio.shm.get()) {
        shm->applied_playback_rate.store(1.0f, std::memory_order_release);
    }
}

extern "C" __declspec(dllexport) int betteram_mixtape_start(const char* output_wav_path, std::uint32_t sample_rate_hz, std::uint32_t channels) {
    const std::filesystem::path target = (output_wav_path && output_wav_path[0] != '\0')
        ? std::filesystem::path(output_wav_path)
        : betteram::core::MixtapeRecorder::make_timestamped_wav_path();
    const std::uint32_t sr = (sample_rate_hz >= 8000u && sample_rate_hz <= 384000u) ? sample_rate_hz : 48000u;
    const std::uint32_t ch = (channels == 1u || channels == 2u) ? channels : 2u;
    std::string err;
    const bool ok = g_audio.mixtape_recorder.start(target, sr, ch, &err);
    if (ok) {
        if (auto* shm = g_audio.shm.get()) {
            shm->mixtape_record_requested.store(1u, std::memory_order_release);
            shm->mixtape_is_recording.store(1u, std::memory_order_release);
        }
    }
    return ok ? 1 : 0;
}

extern "C" __declspec(dllexport) void betteram_mixtape_stop() {
    g_audio.mixtape_recorder.stop();
    g_audio.mixtape_last_requested = false;
    if (auto* shm = g_audio.shm.get()) {
        shm->mixtape_record_requested.store(0u, std::memory_order_release);
        shm->mixtape_is_recording.store(0u, std::memory_order_release);
    }
}

extern "C" __declspec(dllexport) int betteram_mixtape_status(double* elapsed_sec_out, std::uint64_t* bytes_written_out, float* peak_db_out) {
    const auto st = g_audio.mixtape_recorder.status();
    if (elapsed_sec_out) *elapsed_sec_out = st.elapsed_sec;
    if (bytes_written_out) *bytes_written_out = st.bytes_written;
    if (peak_db_out) *peak_db_out = st.peak_db;
    return st.is_recording ? 1 : 0;
}

} // namespace betteram::runtime
