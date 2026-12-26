#include "betteram/core/neural_sing_engine.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <numbers>
#include <stdexcept>
#include <thread>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4100 4127 4201 4244 4267 4324 4458 4505 4996)
#endif
#include "onnxruntime_c_api.h"
#include "dml_provider_factory.h"
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
#endif

#include "signalsmith_stretch_wrapper.hpp"

namespace betteram::core {

namespace {

constexpr double kPi = std::numbers::pi_v<double>;
constexpr double kTwoPi = 2.0 * std::numbers::pi_v<double>;
constexpr float kPiF = std::numbers::pi_v<float>;

inline std::complex<float> cmul(const std::complex<float>& a, const std::complex<float>& b) noexcept {
    return {
        a.real() * b.real() - a.imag() * b.imag(),
        a.real() * b.imag() + a.imag() * b.real(),
    };
}

inline std::size_t reflect_index(std::ptrdiff_t idx, std::ptrdiff_t len) noexcept {
    if (len <= 1) {
        return 0u;
    }
    while (idx < 0 || idx >= len) {
        if (idx < 0) {
            idx = -idx;
        }
        if (idx >= len) {
            idx = 2 * len - 2 - idx;
        }
    }
    return static_cast<std::size_t>(idx);
}

inline float soft_safety_limit(float x) noexcept {
    if (!std::isfinite(x)) {
        return 0.0f;
    }
    constexpr float kKnee = 0.95f;
    constexpr float kHeadroom = 0.049f;
    const float ax = std::abs(x);
    if (ax <= kKnee) {
        return x;
    }
    const float limited = kKnee + kHeadroom * std::tanh((ax - kKnee) / kHeadroom);
    return std::copysign(limited, x);
}

inline float flush_denormal(float x) noexcept {
    return (x > -1e-20f && x < 1e-20f) ? 0.0f : x;
}

inline double sinc_norm(double x) noexcept {
    if (std::abs(x) < 1e-12) {
        return 1.0;
    }
    const double px = kPi * x;
    return std::sin(px) / px;
}

inline double blackman_harris_window(double u) noexcept {
    // u in [-1.0, 1.0] -> x in [0.0, 1.0]
    const double x = std::clamp(0.5 * (u + 1.0), 0.0, 1.0);
    return 0.35875 - 0.48829 * std::cos(kTwoPi * x) + 0.14128 * std::cos(2.0 * kTwoPi * x) -
           0.01168 * std::cos(3.0 * kTwoPi * x);
}

// Signalsmith Stretch helper wrappers isolated under MSVC warning pragmas so template
// instantiations inside third-party headers remain clean under /W4 /WX.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4100 4127 4244 4267 4305 4324 4456 4457 4458 4459 4701 4702 4706)
#endif
inline void signalsmith_preset_default(
    signalsmith::stretch::SignalsmithStretch<float>& stretch,
    std::uint32_t sample_rate_hz) {
    stretch.presetDefault(2, static_cast<float>(sample_rate_hz));
}

inline void signalsmith_reset(signalsmith::stretch::SignalsmithStretch<float>& stretch) {
    stretch.reset();
}

inline void signalsmith_set_semitones(
    signalsmith::stretch::SignalsmithStretch<float>& stretch,
    float semitones) {
    stretch.setTransposeSemitones(semitones);
}

inline int signalsmith_total_latency(
    const signalsmith::stretch::SignalsmithStretch<float>& stretch) noexcept {
    return stretch.inputLatency() + stretch.outputLatency();
}

inline void signalsmith_process_planar(
    signalsmith::stretch::SignalsmithStretch<float>& stretch,
    float* const* in_ptrs,
    float* const* out_ptrs,
    int frames) {
    stretch.process(in_ptrs, frames, out_ptrs, frames);
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

// ============================================================================
// Fast Zero-Latency 3-Band Mid-Side Instant Vocal Estimator
// ============================================================================

struct InstantThreeBandVocalEstimator {
    void configure(std::uint32_t sample_rate_hz) noexcept {
        const double fs = static_cast<double>(std::clamp(sample_rate_hz, 8000u, 384000u));
        sample_rate_hz_ = sample_rate_hz;
        // 1-pole TPT lowpass / highpass coefficients at 220 Hz and 4800 Hz.
        // Complementary subtraction guarantees low + vocal_mid + high == mid identically.
        const double g_low = std::tan(kPi * std::clamp(220.0, 20.0, fs * 0.40) / fs);
        const double g_high = std::tan(kPi * std::clamp(4800.0, 400.0, fs * 0.42) / fs);
        k_low_ = static_cast<float>(g_low / (1.0 + g_low));
        k_high_ = static_cast<float>(g_high / (1.0 + g_high));
        reset();
    }

    void reset() noexcept {
        lp_low_1_ = 0.0f;
        lp_low_2_ = 0.0f;
        lp_high_1_ = 0.0f;
        lp_high_2_ = 0.0f;
    }

    void split_sample(
        float in_l,
        float in_r,
        float& voc_l,
        float& voc_r,
        float& inst_l,
        float& inst_r) noexcept {
        const float mid = 0.5f * (in_l + in_r);
        const float side = 0.5f * (in_l - in_r);

        // Two cascaded TPT lowpass stages at 220 Hz for steeper bass preservation.
        const float v1 = (mid - lp_low_1_) * k_low_;
        const float y1 = v1 + lp_low_1_;
        lp_low_1_ = flush_denormal(y1 + v1);

        const float v2 = (y1 - lp_low_2_) * k_low_;
        const float low = v2 + lp_low_2_;
        lp_low_2_ = flush_denormal(low + v2);

        const float mid_above_bass = mid - low;

        // Two cascaded TPT lowpass stages at 4800 Hz; complement gives crisp air band.
        const float vh1 = (mid_above_bass - lp_high_1_) * k_high_;
        const float yh1 = vh1 + lp_high_1_;
        lp_high_1_ = flush_denormal(yh1 + vh1);

        const float vh2 = (yh1 - lp_high_2_) * k_high_;
        const float vocal_band = vh2 + lp_high_2_;
        lp_high_2_ = flush_denormal(vocal_band + vh2);

        const float high_air = mid_above_bass - vocal_band;

        // Identity check: (low + high_air + side) + vocal_band == mid + side == in_l.
        voc_l = vocal_band;
        voc_r = vocal_band;
        inst_l = low + high_air + side;
        inst_r = low + high_air - side;
    }

    std::uint32_t sample_rate_hz_{48000u};
    float k_low_{0.014f};
    float k_high_{0.24f};
    float lp_low_1_{0.0f};
    float lp_low_2_{0.0f};
    float lp_high_1_{0.0f};
    float lp_high_2_{0.0f};
};

// ============================================================================
// Lock-Free Single-Producer Single-Consumer Frame Ring Buffer
// ============================================================================

template <typename FrameT, std::size_t CapacityPow2>
class SpscFrameRing {
    static_assert((CapacityPow2 & (CapacityPow2 - 1u)) == 0u, "Capacity must be a power of 2");

public:
    SpscFrameRing() : storage_(CapacityPow2) {}

    void reset() noexcept {
        write_idx_.store(0u, std::memory_order_relaxed);
        read_idx_.store(0u, std::memory_order_relaxed);
    }

    [[nodiscard]] std::size_t capacity() const noexcept { return CapacityPow2; }

    [[nodiscard]] std::size_t available_read() const noexcept {
        const std::size_t w = write_idx_.load(std::memory_order_acquire);
        const std::size_t r = read_idx_.load(std::memory_order_acquire);
        return w - r;
    }

    [[nodiscard]] std::size_t available_write() const noexcept {
        const std::size_t used = available_read();
        return (used < CapacityPow2) ? (CapacityPow2 - used) : 0u;
    }

    std::size_t push(const FrameT* frames, std::size_t count) noexcept {
        if (frames == nullptr || count == 0u) {
            return 0u;
        }
        const std::size_t w = write_idx_.load(std::memory_order_relaxed);
        const std::size_t r = read_idx_.load(std::memory_order_acquire);
        const std::size_t used = w - r;
        const std::size_t space = (used < CapacityPow2) ? (CapacityPow2 - used) : 0u;
        const std::size_t to_write = std::min(count, space);
        if (to_write == 0u) {
            return 0u;
        }

        const std::size_t start = w & kMask;
        const std::size_t first = std::min(to_write, CapacityPow2 - start);
        std::memcpy(storage_.data() + start, frames, first * sizeof(FrameT));
        const std::size_t second = to_write - first;
        if (second > 0u) {
            std::memcpy(storage_.data(), frames + first, second * sizeof(FrameT));
        }

        write_idx_.store(w + to_write, std::memory_order_release);
        return to_write;
    }

    std::size_t pop(FrameT* out_frames, std::size_t max_count) noexcept {
        if (out_frames == nullptr || max_count == 0u) {
            return 0u;
        }
        const std::size_t r = read_idx_.load(std::memory_order_relaxed);
        const std::size_t w = write_idx_.load(std::memory_order_acquire);
        const std::size_t avail = w - r;
        const std::size_t to_read = std::min(max_count, avail);
        if (to_read == 0u) {
            return 0u;
        }

        const std::size_t start = r & kMask;
        const std::size_t first = std::min(to_read, CapacityPow2 - start);
        std::memcpy(out_frames, storage_.data() + start, first * sizeof(FrameT));
        const std::size_t second = to_read - first;
        if (second > 0u) {
            std::memcpy(out_frames + first, storage_.data(), second * sizeof(FrameT));
        }

        read_idx_.store(r + to_read, std::memory_order_release);
        return to_read;
    }

    bool pop_one(FrameT& out) noexcept {
        const std::size_t r = read_idx_.load(std::memory_order_relaxed);
        const std::size_t w = write_idx_.load(std::memory_order_acquire);
        if (r == w) {
            return false;
        }
        out = storage_[r & kMask];
        read_idx_.store(r + 1u, std::memory_order_release);
        return true;
    }

    void clear_from_consumer() noexcept {
        const std::size_t w = write_idx_.load(std::memory_order_acquire);
        read_idx_.store(w, std::memory_order_release);
    }

private:
    static constexpr std::size_t kMask = CapacityPow2 - 1u;

    std::vector<FrameT> storage_;
    std::atomic<std::size_t> write_idx_{0u};
    std::uint8_t cache_line_pad_[64]{};
    std::atomic<std::size_t> read_idx_{0u};
};

struct StereoFrame {
    float l{0.0f};
    float r{0.0f};
    std::uint32_t gen{0u};
};

struct StemStereoFrame {
    float voc_l{0.0f};
    float voc_r{0.0f};
    float inst_l{0.0f};
    float inst_r{0.0f};
};

} // namespace

// ============================================================================
// 2. MixedRadixRealFft Implementation
// ============================================================================

MixedRadixRealFft::MixedRadixRealFft(std::size_t fft_size) {
    configure(fft_size);
}

void MixedRadixRealFft::configure(std::size_t fft_size) {
    if (fft_size < 2u || (fft_size & 1u) != 0u) {
        throw std::invalid_argument("MixedRadixRealFft requires an even fft_size >= 2");
    }

    const std::size_t half = fft_size / 2u;
    std::vector<std::size_t> radices;
    std::size_t rem = half;
    while (rem % 4u == 0u) {
        radices.push_back(4u);
        rem /= 4u;
    }
    while (rem % 2u == 0u) {
        radices.push_back(2u);
        rem /= 2u;
    }
    while (rem % 3u == 0u) {
        radices.push_back(3u);
        rem /= 3u;
    }
    while (rem % 5u == 0u) {
        radices.push_back(5u);
        rem /= 5u;
    }
    if (rem != 1u) {
        throw std::invalid_argument("MixedRadixRealFft supports only even 2^a * 3^b * 5^c sizes");
    }

    n_ = fft_size;
    half_n_ = half;
    stages_.clear();
    stages_.reserve(radices.size());

    std::size_t m = 1u;
    for (const std::size_t r : radices) {
        Stage stage{};
        stage.radix = r;
        stage.m = m;
        stage.s = half_n_ / (r * m);
        stage.twiddles.resize((r - 1u) * m);
        const double rm_d = static_cast<double>(r * m);
        for (std::size_t k = 1u; k < r; ++k) {
            for (std::size_t q = 0u; q < m; ++q) {
                const double angle = -kTwoPi * static_cast<double>(k * q) / rm_d;
                stage.twiddles[(k - 1u) * m + q] = {
                    static_cast<float>(std::cos(angle)),
                    static_cast<float>(std::sin(angle)),
                };
            }
        }
        stages_.push_back(std::move(stage));
        m *= r;
    }

    real_twiddles_.resize(half_n_);
    const double n_d = static_cast<double>(n_);
    for (std::size_t k = 0u; k < half_n_; ++k) {
        const double angle = -kTwoPi * static_cast<double>(k) / n_d;
        real_twiddles_[k] = {
            static_cast<float>(std::cos(angle)),
            static_cast<float>(std::sin(angle)),
        };
    }

    buf_a_.assign(half_n_, std::complex<float>{0.0f, 0.0f});
    buf_b_.assign(half_n_, std::complex<float>{0.0f, 0.0f});
}

void MixedRadixRealFft::complex_fft(bool inverse_transform) {
    if (stages_.empty()) {
        return;
    }

    const float sign = inverse_transform ? 1.0f : -1.0f;

    // Radix-3 constants
    constexpr float kC3 = -0.5f;
    const float kS3 = sign * 0.86602540378443864676f;

    // Radix-5 constants
    constexpr float kC51 = 0.30901699437494742410f;
    const float kS51 = sign * 0.95105651629515357212f;
    constexpr float kC52 = -0.80901699437494742410f;
    const float kS52 = sign * 0.58778525229247312917f;

    std::complex<float>* src = buf_a_.data();
    std::complex<float>* dst = buf_b_.data();

    for (const Stage& stage : stages_) {
        const std::size_t r = stage.radix;
        const std::size_t m = stage.m;
        const std::size_t s = stage.s;
        const std::size_t rm = r * m;
        const std::size_t sm = s * m;
        const std::complex<float>* tw = stage.twiddles.data();

        auto get_tw = [tw, m, inverse_transform](std::size_t k_minus_1, std::size_t q) noexcept {
            const std::complex<float> w = tw[k_minus_1 * m + q];
            return inverse_transform ? std::complex<float>{w.real(), -w.imag()} : w;
        };

        if (r == 2u) {
            for (std::size_t j = 0u; j < s; ++j) {
                const std::complex<float>* in_base = src + j * m;
                std::complex<float>* out_base = dst + j * rm;
                for (std::size_t q = 0u; q < m; ++q) {
                    const std::complex<float> a0 = in_base[q];
                    const std::complex<float> a1 = cmul(in_base[sm + q], get_tw(0u, q));
                    out_base[q] = a0 + a1;
                    out_base[q + m] = a0 - a1;
                }
            }
        } else if (r == 4u) {
            for (std::size_t j = 0u; j < s; ++j) {
                const std::complex<float>* in_base = src + j * m;
                std::complex<float>* out_base = dst + j * rm;
                for (std::size_t q = 0u; q < m; ++q) {
                    const std::complex<float> a0 = in_base[q];
                    const std::complex<float> a1 = cmul(in_base[sm + q], get_tw(0u, q));
                    const std::complex<float> a2 = cmul(in_base[2u * sm + q], get_tw(1u, q));
                    const std::complex<float> a3 = cmul(in_base[3u * sm + q], get_tw(2u, q));

                    const std::complex<float> t0 = a0 + a2;
                    const std::complex<float> t1 = a0 - a2;
                    const std::complex<float> t2 = a1 + a3;
                    const std::complex<float> t3 = a1 - a3;
                    // Multiply t3 by W_4^1 = (0, sign): (-sign * t3.im, sign * t3.re)
                    const std::complex<float> t3_rot{-sign * t3.imag(), sign * t3.real()};

                    out_base[q] = t0 + t2;
                    out_base[q + m] = t1 + t3_rot;
                    out_base[q + 2u * m] = t0 - t2;
                    out_base[q + 3u * m] = t1 - t3_rot;
                }
            }
        } else if (r == 3u) {
            for (std::size_t j = 0u; j < s; ++j) {
                const std::complex<float>* in_base = src + j * m;
                std::complex<float>* out_base = dst + j * rm;
                for (std::size_t q = 0u; q < m; ++q) {
                    const std::complex<float> a0 = in_base[q];
                    const std::complex<float> a1 = cmul(in_base[sm + q], get_tw(0u, q));
                    const std::complex<float> a2 = cmul(in_base[2u * sm + q], get_tw(1u, q));

                    const std::complex<float> t1 = a1 + a2;
                    const std::complex<float> t2 = a1 - a2;
                    const std::complex<float> m1{
                        a0.real() + kC3 * t1.real(),
                        a0.imag() + kC3 * t1.imag(),
                    };
                    const std::complex<float> m2{
                        -kS3 * t2.imag(),
                        kS3 * t2.real(),
                    };

                    out_base[q] = a0 + t1;
                    out_base[q + m] = m1 + m2;
                    out_base[q + 2u * m] = m1 - m2;
                }
            }
        } else if (r == 5u) {
            for (std::size_t j = 0u; j < s; ++j) {
                const std::complex<float>* in_base = src + j * m;
                std::complex<float>* out_base = dst + j * rm;
                for (std::size_t q = 0u; q < m; ++q) {
                    const std::complex<float> a0 = in_base[q];
                    const std::complex<float> a1 = cmul(in_base[sm + q], get_tw(0u, q));
                    const std::complex<float> a2 = cmul(in_base[2u * sm + q], get_tw(1u, q));
                    const std::complex<float> a3 = cmul(in_base[3u * sm + q], get_tw(2u, q));
                    const std::complex<float> a4 = cmul(in_base[4u * sm + q], get_tw(3u, q));

                    const std::complex<float> t1 = a1 + a4;
                    const std::complex<float> t2 = a2 + a3;
                    const std::complex<float> t3 = a1 - a4;
                    const std::complex<float> t4 = a2 - a3;

                    const std::complex<float> m1{
                        a0.real() + kC51 * t1.real() + kC52 * t2.real(),
                        a0.imag() + kC51 * t1.imag() + kC52 * t2.imag(),
                    };
                    const std::complex<float> m2{
                        a0.real() + kC52 * t1.real() + kC51 * t2.real(),
                        a0.imag() + kC52 * t1.imag() + kC51 * t2.imag(),
                    };
                    const std::complex<float> n1{
                        -(kS51 * t3.imag() + kS52 * t4.imag()),
                        kS51 * t3.real() + kS52 * t4.real(),
                    };
                    const std::complex<float> n2{
                        -(kS52 * t3.imag() - kS51 * t4.imag()),
                        kS52 * t3.real() - kS51 * t4.real(),
                    };

                    out_base[q] = a0 + t1 + t2;
                    out_base[q + m] = m1 + n1;
                    out_base[q + 2u * m] = m2 + n2;
                    out_base[q + 3u * m] = m2 - n2;
                    out_base[q + 4u * m] = m1 - n1;
                }
            }
        }

        std::swap(src, dst);
    }

    if (src != buf_a_.data()) {
        std::memcpy(buf_a_.data(), src, half_n_ * sizeof(std::complex<float>));
    }
}

void MixedRadixRealFft::forward(const float* time_in, std::complex<float>* freq_out) {
    if (n_ < 2u || time_in == nullptr || freq_out == nullptr) {
        return;
    }

    for (std::size_t k = 0u; k < half_n_; ++k) {
        buf_a_[k] = {time_in[2u * k], time_in[2u * k + 1u]};
    }

    complex_fft(false);

    const std::complex<float>* z = buf_a_.data();
    freq_out[0] = {z[0].real() + z[0].imag(), 0.0f};
    freq_out[half_n_] = {z[0].real() - z[0].imag(), 0.0f};

    for (std::size_t k = 1u; k < half_n_; ++k) {
        const std::complex<float> a = z[k];
        const std::complex<float> b = std::conj(z[half_n_ - k]);
        const std::complex<float> e{
            0.5f * (a.real() + b.real()),
            0.5f * (a.imag() + b.imag()),
        };
        const std::complex<float> o{
            0.5f * (a.imag() - b.imag()),
            -0.5f * (a.real() - b.real()),
        };
        freq_out[k] = e + cmul(real_twiddles_[k], o);
    }
}

void MixedRadixRealFft::inverse(const std::complex<float>* freq_in, float* time_out) {
    if (n_ < 2u || freq_in == nullptr || time_out == nullptr) {
        return;
    }

    buf_a_[0] = {
        0.5f * (freq_in[0].real() + freq_in[half_n_].real()),
        0.5f * (freq_in[0].real() - freq_in[half_n_].real()),
    };

    for (std::size_t k = 1u; k < half_n_; ++k) {
        const std::complex<float> xk = freq_in[k];
        const std::complex<float> xm_conj = std::conj(freq_in[half_n_ - k]);
        const std::complex<float> e{
            0.5f * (xk.real() + xm_conj.real()),
            0.5f * (xk.imag() + xm_conj.imag()),
        };
        const std::complex<float> d{
            0.5f * (xk.real() - xm_conj.real()),
            0.5f * (xk.imag() - xm_conj.imag()),
        };
        const std::complex<float> w_conj{
            real_twiddles_[k].real(),
            -real_twiddles_[k].imag(),
        };
        const std::complex<float> o = cmul(w_conj, d);
        buf_a_[k] = {e.real() - o.imag(), e.imag() + o.real()};
    }

    complex_fft(true);

    const float inv_half = 1.0f / static_cast<float>(half_n_);
    const std::complex<float>* z = buf_a_.data();
    for (std::size_t k = 0u; k < half_n_; ++k) {
        time_out[2u * k] = z[k].real() * inv_half;
        time_out[2u * k + 1u] = z[k].imag() * inv_half;
    }
}

// ============================================================================
// 3. MdxStft Implementation
// ============================================================================

MdxStft::MdxStft(const NeuralSingModelSpec& spec) {
    configure(spec);
}

void MdxStft::configure(const NeuralSingModelSpec& spec) {
    spec_ = spec;
    fft_.configure(spec_.fft_size);

    const std::size_t n_fft = static_cast<std::size_t>(spec_.fft_size);
    const std::size_t chunk_len = spec_.chunk_samples();
    const std::size_t padded_len = chunk_len + n_fft;

    // Periodic Hann window matching torch.hann_window(fft_size, periodic=True).
    window_.resize(n_fft);
    const double n_fft_d = static_cast<double>(n_fft);
    for (std::size_t n = 0u; n < n_fft; ++n) {
        window_[n] = static_cast<float>(0.5 * (1.0 - std::cos(kTwoPi * static_cast<double>(n) / n_fft_d)));
    }

    padded_buf_.assign(padded_len, 0.0f);
    frame_buf_.assign(n_fft, 0.0f);
    spec_buf_.assign(fft_.spectrum_bins(), std::complex<float>{0.0f, 0.0f});
    ola_buf_.assign(padded_len, 0.0f);
    win_sq_buf_.assign(padded_len, 0.0f);
}

void MdxStft::forward_channel(
    const float* channel_in,
    std::size_t frames_count,
    float* real_plane,
    float* imag_plane,
    std::size_t shift_frames) {
    const std::size_t n_fft = static_cast<std::size_t>(spec_.fft_size);
    const std::size_t hop = static_cast<std::size_t>(spec_.fft_hop);
    const std::size_t pad = n_fft / 2u;
    const std::size_t chunk_len = spec_.chunk_samples();
    const std::size_t num_frames = static_cast<std::size_t>(spec_.frames);
    const std::size_t max_bins = std::min<std::size_t>(
        static_cast<std::size_t>(spec_.bins),
        fft_.spectrum_bins());

    // Build center reflect-padded buffer matching torch.stft(..., center=True, pad_mode='reflect').
    const std::size_t copy_len = std::min(frames_count, chunk_len);
    std::fill(padded_buf_.begin(), padded_buf_.end(), 0.0f);

    if (copy_len > 0u && channel_in != nullptr) {
        std::memcpy(padded_buf_.data() + pad, channel_in, copy_len * sizeof(float));
        const std::ptrdiff_t src_len = static_cast<std::ptrdiff_t>(chunk_len);
        for (std::size_t i = 0u; i < pad; ++i) {
            const std::ptrdiff_t left_idx = -static_cast<std::ptrdiff_t>(pad - i);
            padded_buf_[i] = padded_buf_[pad + reflect_index(left_idx, src_len)];

            const std::ptrdiff_t right_idx = src_len + static_cast<std::ptrdiff_t>(i);
            padded_buf_[pad + chunk_len + i] = padded_buf_[pad + reflect_index(right_idx, src_len)];
        }
    }

    auto compute_frame = [&](std::size_t t) noexcept {
        const float* seg = padded_buf_.data() + t * hop;
        for (std::size_t n = 0u; n < n_fft; ++n) {
            frame_buf_[n] = seg[n] * window_[n];
        }
        fft_.forward(frame_buf_.data(), spec_buf_.data());

        for (std::size_t b = 0u; b < max_bins; ++b) {
            const std::size_t dst_idx = b * num_frames + t;
            real_plane[dst_idx] = spec_buf_[b].real();
            imag_plane[dst_idx] = spec_buf_[b].imag();
        }
    };

    const std::size_t left_clean = (pad + hop - 1u) / hop;
    const std::size_t right_margin_frames = (n_fft - pad + hop - 1u) / hop;
    if (shift_frames > 0u &&
        copy_len == chunk_len &&
        num_frames > shift_frames + left_clean + right_margin_frames) {
        const std::size_t keep_end = num_frames - shift_frames - right_margin_frames;
        if (keep_end > left_clean) {
            const std::size_t keep_cnt = keep_end - left_clean;
            for (std::size_t b = 0u; b < max_bins; ++b) {
                const std::size_t row_off = b * num_frames;
                std::memmove(
                    real_plane + row_off + left_clean,
                    real_plane + row_off + left_clean + shift_frames,
                    keep_cnt * sizeof(float));
                std::memmove(
                    imag_plane + row_off + left_clean,
                    imag_plane + row_off + left_clean + shift_frames,
                    keep_cnt * sizeof(float));
            }
            for (std::size_t t = 0u; t < left_clean; ++t) {
                compute_frame(t);
            }
            for (std::size_t t = keep_end; t < num_frames; ++t) {
                compute_frame(t);
            }
            return;
        }
    }

    for (std::size_t t = 0u; t < num_frames; ++t) {
        compute_frame(t);
    }
}

void MdxStft::inverse_channel(
    const float* real_plane,
    const float* imag_plane,
    float* channel_out,
    std::size_t frames_count,
    std::uint32_t clear_low_bins,
    std::size_t out_start,
    std::size_t out_end) {
    const std::size_t n_fft = static_cast<std::size_t>(spec_.fft_size);
    const std::size_t hop = static_cast<std::size_t>(spec_.fft_hop);
    const std::size_t pad = n_fft / 2u;
    const std::size_t chunk_len = spec_.chunk_samples();
    const std::size_t num_frames = static_cast<std::size_t>(spec_.frames);
    const std::size_t total_bins = fft_.spectrum_bins();
    const std::size_t max_bins = std::min<std::size_t>(
        static_cast<std::size_t>(spec_.bins),
        total_bins);
    const std::size_t start_bin = std::min<std::size_t>(
        static_cast<std::size_t>(clear_low_bins),
        max_bins);

    const std::size_t out_len = std::min(frames_count, chunk_len);
    const bool partial = (out_end > out_start && out_end <= out_len);
    const std::size_t range_begin = partial ? out_start : 0u;
    const std::size_t range_end = partial ? out_end : out_len;

    const std::size_t t_start =
        (partial && (pad + range_begin > n_fft)) ? ((pad + range_begin - n_fft) / hop) : 0u;
    const std::size_t t_end =
        partial ? std::min<std::size_t>(num_frames, ((pad + range_end) / hop) + 1u) : num_frames;

    if (partial) {
        const std::size_t buf_lo = std::min(ola_buf_.size(), t_start * hop);
        const std::size_t buf_hi = std::min(ola_buf_.size(), ((t_end > 0u ? (t_end - 1u) : 0u) * hop) + n_fft);
        if (buf_hi > buf_lo) {
            std::fill(ola_buf_.begin() + static_cast<std::ptrdiff_t>(buf_lo),
                      ola_buf_.begin() + static_cast<std::ptrdiff_t>(buf_hi), 0.0f);
            std::fill(win_sq_buf_.begin() + static_cast<std::ptrdiff_t>(buf_lo),
                      win_sq_buf_.begin() + static_cast<std::ptrdiff_t>(buf_hi), 0.0f);
        }
    } else {
        std::fill(ola_buf_.begin(), ola_buf_.end(), 0.0f);
        std::fill(win_sq_buf_.begin(), win_sq_buf_.end(), 0.0f);
    }

    for (std::size_t t = t_start; t < t_end; ++t) {
        for (std::size_t b = 0u; b < start_bin; ++b) {
            spec_buf_[b] = {0.0f, 0.0f};
        }
        for (std::size_t b = start_bin; b < max_bins; ++b) {
            const std::size_t src_idx = b * num_frames + t;
            spec_buf_[b] = {real_plane[src_idx], imag_plane[src_idx]};
        }
        for (std::size_t b = max_bins; b < total_bins; ++b) {
            spec_buf_[b] = {0.0f, 0.0f};
        }

        fft_.inverse(spec_buf_.data(), frame_buf_.data());

        float* ola = ola_buf_.data() + t * hop;
        float* wsq = win_sq_buf_.data() + t * hop;
        for (std::size_t n = 0u; n < n_fft; ++n) {
            const float w = window_[n];
            ola[n] += frame_buf_[n] * w;
            wsq[n] += w * w;
        }
    }

    for (std::size_t i = range_begin; i < range_end; ++i) {
        const float denom = win_sq_buf_[pad + i];
        channel_out[i] = (denom > 1e-8f) ? (ola_buf_[pad + i] / denom) : 0.0f;
    }
    if (!partial) {
        for (std::size_t i = out_len; i < frames_count; ++i) {
            channel_out[i] = 0.0f;
        }
    }
}

void MdxStft::forward_planar(
    const float* in_l,
    const float* in_r,
    std::size_t frames_count,
    float* out_tensor_1x4xBxF) {
    forward_planar_shifted(in_l, in_r, frames_count, out_tensor_1x4xBxF, 0u);
}

void MdxStft::forward_planar_shifted(
    const float* in_l,
    const float* in_r,
    std::size_t frames_count,
    float* in_out_tensor_1x4xBxF,
    std::size_t shift_frames) {
    if (!fft_.is_configured() || in_out_tensor_1x4xBxF == nullptr) {
        return;
    }
    const std::size_t plane_stride =
        static_cast<std::size_t>(spec_.bins) * static_cast<std::size_t>(spec_.frames);
    forward_channel(
        in_l,
        frames_count,
        in_out_tensor_1x4xBxF,
        in_out_tensor_1x4xBxF + plane_stride,
        shift_frames);
    forward_channel(
        in_r,
        frames_count,
        in_out_tensor_1x4xBxF + 2u * plane_stride,
        in_out_tensor_1x4xBxF + 3u * plane_stride,
        shift_frames);
}

void MdxStft::forward(
    const float* interleaved_lr,
    std::size_t frames_count,
    float* out_tensor_1x4xBxF) {
    if (!fft_.is_configured() || interleaved_lr == nullptr || out_tensor_1x4xBxF == nullptr) {
        return;
    }
    std::vector<float> tmp_l(frames_count);
    std::vector<float> tmp_r(frames_count);
    for (std::size_t i = 0u; i < frames_count; ++i) {
        tmp_l[i] = interleaved_lr[2u * i];
        tmp_r[i] = interleaved_lr[2u * i + 1u];
    }
    forward_planar(tmp_l.data(), tmp_r.data(), frames_count, out_tensor_1x4xBxF);
}

void MdxStft::inverse_planar(
    const float* in_tensor_1x4xBxF,
    float* out_l,
    float* out_r,
    std::size_t frames_count,
    std::uint32_t clear_low_bins) {
    inverse_planar_range(in_tensor_1x4xBxF, out_l, out_r, frames_count, 0u, 0u, clear_low_bins);
}

void MdxStft::inverse_planar_range(
    const float* in_tensor_1x4xBxF,
    float* out_l,
    float* out_r,
    std::size_t frames_count,
    std::size_t out_start,
    std::size_t out_end,
    std::uint32_t clear_low_bins) {
    if (!fft_.is_configured() || in_tensor_1x4xBxF == nullptr || out_l == nullptr || out_r == nullptr) {
        return;
    }
    const std::size_t plane_stride =
        static_cast<std::size_t>(spec_.bins) * static_cast<std::size_t>(spec_.frames);
    inverse_channel(
        in_tensor_1x4xBxF,
        in_tensor_1x4xBxF + plane_stride,
        out_l,
        frames_count,
        clear_low_bins,
        out_start,
        out_end);
    inverse_channel(
        in_tensor_1x4xBxF + 2u * plane_stride,
        in_tensor_1x4xBxF + 3u * plane_stride,
        out_r,
        frames_count,
        clear_low_bins,
        out_start,
        out_end);
}

void MdxStft::inverse(
    const float* in_tensor_1x4xBxF,
    float* out_interleaved_lr,
    std::size_t frames_count,
    std::uint32_t clear_low_bins) {
    if (!fft_.is_configured() || in_tensor_1x4xBxF == nullptr || out_interleaved_lr == nullptr) {
        return;
    }
    std::vector<float> tmp_l(frames_count);
    std::vector<float> tmp_r(frames_count);
    inverse_planar(in_tensor_1x4xBxF, tmp_l.data(), tmp_r.data(), frames_count, clear_low_bins);
    for (std::size_t i = 0u; i < frames_count; ++i) {
        out_interleaved_lr[2u * i] = tmp_l[i];
        out_interleaved_lr[2u * i + 1u] = tmp_r[i];
    }
}

// ============================================================================
// 4. StereoResampler Implementation
// ============================================================================

StereoResampler::StereoResampler(std::uint32_t in_rate_hz, std::uint32_t out_rate_hz) {
    configure(in_rate_hz, out_rate_hz);
}

void StereoResampler::configure(std::uint32_t in_rate_hz, std::uint32_t out_rate_hz) {
    in_rate_hz_ = std::max(8000u, in_rate_hz);
    out_rate_hz_ = std::max(8000u, out_rate_hz);
    step_ratio_ = static_cast<double>(in_rate_hz_) / static_cast<double>(out_rate_hz_);

    if (is_bypass()) {
        half_width_ = 8;
        taps_ = 16;
        phase_table_.clear();
        history_lr_.clear();
        frac_pos_ = 0.0;
        return;
    }

    half_width_ = std::clamp(
        static_cast<int>(std::ceil(8.0 * std::max(1.0, step_ratio_))),
        8,
        48);
    taps_ = 2 * half_width_;
    rebuild_table();
    reset();
}

void StereoResampler::reset() noexcept {
    if (is_bypass()) {
        frac_pos_ = 0.0;
        history_lr_.clear();
        return;
    }
    history_lr_.assign(static_cast<std::size_t>(taps_) * 2u, 0.0f);
    frac_pos_ = static_cast<double>(half_width_ - 1);
}

void StereoResampler::rebuild_table() {
    const double cutoff = 0.90 * std::min(1.0, static_cast<double>(out_rate_hz_) / static_cast<double>(in_rate_hz_));
    const double hw_d = static_cast<double>(half_width_);
    phase_table_.assign(static_cast<std::size_t>(kNumPhases + 1) * static_cast<std::size_t>(taps_), 0.0f);

    for (int p = 0; p <= kNumPhases; ++p) {
        const double frac = static_cast<double>(p) / static_cast<double>(kNumPhases);
        float* row = phase_table_.data() + static_cast<std::size_t>(p) * static_cast<std::size_t>(taps_);
        double sum = 0.0;
        for (int t = 0; t < taps_; ++t) {
            const double offset = static_cast<double>(t - (half_width_ - 1)) - frac;
            const double u = offset / hw_d;
            double h = 0.0;
            if (std::abs(u) <= 1.0) {
                h = cutoff * sinc_norm(cutoff * offset) * blackman_harris_window(u);
            }
            row[t] = static_cast<float>(h);
            sum += h;
        }
        if (std::abs(sum) > 1e-12) {
            const float inv_sum = static_cast<float>(1.0 / sum);
            for (int t = 0; t < taps_; ++t) {
                row[t] *= inv_sum;
            }
        }
    }
}

std::size_t StereoResampler::process(
    const float* in_lr,
    std::size_t in_frames,
    std::vector<float>& out_lr) {
    if (in_lr == nullptr || in_frames == 0u) {
        out_lr.clear();
        return 0u;
    }

    if (is_bypass()) {
        out_lr.resize(in_frames * 2u);
        std::memcpy(out_lr.data(), in_lr, in_frames * 2u * sizeof(float));
        return in_frames;
    }

    if (phase_table_.empty()) {
        rebuild_table();
        reset();
    }

    const std::size_t hist_frames = history_lr_.size() / 2u;
    const std::size_t total_frames = hist_frames + in_frames;
    work_lr_.resize(total_frames * 2u);
    if (hist_frames > 0u) {
        std::memcpy(work_lr_.data(), history_lr_.data(), hist_frames * 2u * sizeof(float));
    }
    std::memcpy(work_lr_.data() + hist_frames * 2u, in_lr, in_frames * 2u * sizeof(float));

    const std::size_t est_out =
        static_cast<std::size_t>(std::ceil(static_cast<double>(in_frames) / step_ratio_)) + 8u;
    out_lr.clear();
    out_lr.reserve(est_out * 2u);

    const double limit = static_cast<double>(total_frames) - static_cast<double>(half_width_);
    const float* src = work_lr_.data();
    const std::size_t taps_u = static_cast<std::size_t>(taps_);

    while (frac_pos_ < limit) {
        const int center = static_cast<int>(std::floor(frac_pos_));
        const double frac = frac_pos_ - static_cast<double>(center);
        const double phase_f = frac * static_cast<double>(kNumPhases);
        const int p0 = std::clamp(static_cast<int>(std::floor(phase_f)), 0, kNumPhases - 1);
        const float alpha = static_cast<float>(phase_f - static_cast<double>(p0));

        const float* row0 = phase_table_.data() + static_cast<std::size_t>(p0) * taps_u;
        const float* row1 = phase_table_.data() + static_cast<std::size_t>(p0 + 1) * taps_u;

        const int base_idx = center - (half_width_ - 1);
        float acc_l = 0.0f;
        float acc_r = 0.0f;
        for (int t = 0; t < taps_; ++t) {
            const float w = row0[t] + alpha * (row1[t] - row0[t]);
            const std::size_t si = static_cast<std::size_t>(base_idx + t) * 2u;
            acc_l += src[si] * w;
            acc_r += src[si + 1u] * w;
        }
        out_lr.push_back(acc_l);
        out_lr.push_back(acc_r);
        frac_pos_ += step_ratio_;
    }

    const int consumed = std::max(0, static_cast<int>(std::floor(frac_pos_)) - (half_width_ - 1));
    const std::size_t consumed_u = std::min<std::size_t>(static_cast<std::size_t>(consumed), total_frames);
    const std::size_t remain = total_frames - consumed_u;
    history_lr_.resize(remain * 2u);
    if (remain > 0u) {
        std::memcpy(history_lr_.data(), work_lr_.data() + consumed_u * 2u, remain * 2u * sizeof(float));
    }
    frac_pos_ -= static_cast<double>(consumed_u);

    return out_lr.size() / 2u;
}

std::size_t StereoResampler::resample_block(
    const float* in_lr,
    std::size_t in_frames,
    std::uint32_t in_rate_hz,
    std::uint32_t out_rate_hz,
    std::vector<float>& out_lr) {
    if (in_lr == nullptr || in_frames == 0u) {
        out_lr.clear();
        return 0u;
    }

    const std::uint32_t safe_in = std::max(8000u, in_rate_hz);
    const std::uint32_t safe_out = std::max(8000u, out_rate_hz);
    if (safe_in == safe_out) {
        out_lr.resize(in_frames * 2u);
        std::memcpy(out_lr.data(), in_lr, in_frames * 2u * sizeof(float));
        return in_frames;
    }

    const double ratio = static_cast<double>(safe_in) / static_cast<double>(safe_out);
    const std::size_t out_frames = std::max<std::size_t>(
        1u,
        static_cast<std::size_t>(std::llround(
            static_cast<double>(in_frames) * static_cast<double>(safe_out) / static_cast<double>(safe_in))));

    StereoResampler table_holder(safe_in, safe_out);
    const int hw = table_holder.half_width_;
    const int taps = table_holder.taps_;
    const std::size_t taps_u = static_cast<std::size_t>(taps);
    const int last_in = static_cast<int>(in_frames) - 1;

    out_lr.resize(out_frames * 2u);
    for (std::size_t o = 0u; o < out_frames; ++o) {
        const double pos = static_cast<double>(o) * ratio;
        const int center = static_cast<int>(std::floor(pos));
        const double frac = pos - static_cast<double>(center);
        const double phase_f = frac * static_cast<double>(kNumPhases);
        const int p0 = std::clamp(static_cast<int>(std::floor(phase_f)), 0, kNumPhases - 1);
        const float alpha = static_cast<float>(phase_f - static_cast<double>(p0));

        const float* row0 = table_holder.phase_table_.data() + static_cast<std::size_t>(p0) * taps_u;
        const float* row1 = table_holder.phase_table_.data() + static_cast<std::size_t>(p0 + 1) * taps_u;

        const int base_idx = center - (hw - 1);
        float acc_l = 0.0f;
        float acc_r = 0.0f;
        for (int t = 0; t < taps; ++t) {
            const int clamped_idx = std::clamp(base_idx + t, 0, last_in);
            const float w = row0[t] + alpha * (row1[t] - row0[t]);
            const std::size_t si = static_cast<std::size_t>(clamped_idx) * 2u;
            acc_l += in_lr[si] * w;
            acc_r += in_lr[si + 1u] * w;
        }
        out_lr[2u * o] = acc_l;
        out_lr[2u * o + 1u] = acc_r;
    }

    return out_frames;
}

// ============================================================================
// 5. OnnxDirectMlVocalModel Implementation (Zero static link on onnxruntime.lib)
// ============================================================================

struct OnnxDirectMlVocalModel::Impl {
    NeuralSingModelSpec spec{kVocFtSpec};
    std::string provider_name{"Unloaded"};
    bool is_gpu{false};
    bool loaded{false};
    std::mutex run_mutex;

#if defined(_WIN32)
    using OrtGetApiBaseFn = const OrtApiBase*(ORT_API_CALL*)(void);

    HMODULE dll_handle{nullptr};
    const OrtApi* api{nullptr};
    std::uint32_t api_version{0u};
    OrtEnv* env{nullptr};
    OrtSession* session{nullptr};
    OrtMemoryInfo* mem_info{nullptr};
    std::string input_name{"input"};
    std::string output_name{"output"};
#endif

    void release_all() noexcept {
#if defined(_WIN32)
        if (api != nullptr) {
            if (session != nullptr) {
                api->ReleaseSession(session);
                session = nullptr;
            }
            if (mem_info != nullptr) {
                api->ReleaseMemoryInfo(mem_info);
                mem_info = nullptr;
            }
            if (env != nullptr) {
                api->ReleaseEnv(env);
                env = nullptr;
            }
        }
        api = nullptr;
        api_version = 0u;
        if (dll_handle != nullptr) {
            FreeLibrary(dll_handle);
            dll_handle = nullptr;
        }
        input_name = "input";
        output_name = "output";
#endif
        loaded = false;
        is_gpu = false;
        provider_name = "Unloaded";
    }

    ~Impl() {
        release_all();
    }
};

OnnxDirectMlVocalModel::OnnxDirectMlVocalModel() : impl_(std::make_unique<Impl>()) {}

OnnxDirectMlVocalModel::~OnnxDirectMlVocalModel() = default;

OnnxDirectMlVocalModel::OnnxDirectMlVocalModel(OnnxDirectMlVocalModel&&) noexcept = default;
OnnxDirectMlVocalModel& OnnxDirectMlVocalModel::operator=(OnnxDirectMlVocalModel&&) noexcept = default;

std::filesystem::path OnnxDirectMlVocalModel::default_models_dir() {
#if defined(_WIN32)
    wchar_t buf[MAX_PATH]{};
    const DWORD len = GetEnvironmentVariableW(L"USERPROFILE", buf, static_cast<DWORD>(std::size(buf)));
    if (len > 0u && len < std::size(buf)) {
        return std::filesystem::path(buf) / L".betteram" / L"models";
    }
#endif
    return std::filesystem::path(".betteram") / "models";
}

std::filesystem::path OnnxDirectMlVocalModel::find_onnxruntime_dll(
    const std::filesystem::path& preferred_dir) {
#if defined(_WIN32)
    std::error_code ec;
    if (!preferred_dir.empty()) {
        const auto candidate = preferred_dir / L"onnxruntime.dll";
        if (std::filesystem::is_regular_file(candidate, ec)) {
            return candidate;
        }
    }

    const auto user_candidate = default_models_dir() / L"onnxruntime.dll";
    if (std::filesystem::is_regular_file(user_candidate, ec)) {
        return user_candidate;
    }

    wchar_t exe_path[MAX_PATH]{};
    const DWORD exe_len = GetModuleFileNameW(nullptr, exe_path, static_cast<DWORD>(std::size(exe_path)));
    if (exe_len > 0u && exe_len < std::size(exe_path)) {
        const auto exe_candidate = std::filesystem::path(exe_path).parent_path() / L"onnxruntime.dll";
        if (std::filesystem::is_regular_file(exe_candidate, ec)) {
            return exe_candidate;
        }
    }

    return std::filesystem::path(L"onnxruntime.dll");
#else
    (void)preferred_dir;
    return {};
#endif
}

bool OnnxDirectMlVocalModel::load(
    const std::filesystem::path& model_path,
    const NeuralSingModelSpec& spec,
    const std::filesystem::path& runtime_dir,
    std::string* error_out) {
    std::lock_guard<std::mutex> lock(impl_->run_mutex);
    impl_->release_all();
    impl_->spec = spec;

    auto set_error = [error_out](const std::string& msg) {
        if (error_out != nullptr) {
            *error_out = msg;
        }
    };

#if !defined(_WIN32)
    (void)model_path;
    (void)runtime_dir;
    set_error("OnnxDirectMlVocalModel is only supported on Windows");
    return false;
#else
    std::error_code ec;
    if (!std::filesystem::is_regular_file(model_path, ec)) {
        set_error("ONNX model file not found: " + model_path.string());
        return false;
    }

    std::filesystem::path dll_path = find_onnxruntime_dll(
        runtime_dir.empty() ? model_path.parent_path() : runtime_dir);

    HMODULE hmod = nullptr;
    if (dll_path.is_absolute()) {
        hmod = LoadLibraryExW(dll_path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    }
    if (hmod == nullptr) {
        hmod = LoadLibraryW(dll_path.c_str());
    }
    if (hmod == nullptr && dll_path != L"onnxruntime.dll") {
        hmod = LoadLibraryW(L"onnxruntime.dll");
    }
    if (hmod == nullptr) {
        set_error("Failed to load onnxruntime.dll (searched: " + dll_path.string() + ")");
        return false;
    }
    impl_->dll_handle = hmod;

    const auto get_api_base =
        reinterpret_cast<Impl::OrtGetApiBaseFn>(GetProcAddress(hmod, "OrtGetApiBase"));
    if (get_api_base == nullptr) {
        impl_->release_all();
        set_error("onnxruntime.dll does not export OrtGetApiBase");
        return false;
    }

    const OrtApiBase* api_base = get_api_base();
    if (api_base == nullptr || api_base->GetApi == nullptr) {
        impl_->release_all();
        set_error("OrtGetApiBase returned null");
        return false;
    }

    // Prefer header version (20), falling back gracefully for 1.17..1.19 DLLs.
    const std::array<std::uint32_t, 4> kCandidateVersions{ORT_API_VERSION, 19u, 18u, 17u};
    const OrtApi* api = nullptr;
    std::uint32_t chosen_version = 0u;
    for (const std::uint32_t ver : kCandidateVersions) {
        api = api_base->GetApi(ver);
        if (api != nullptr) {
            chosen_version = ver;
            break;
        }
    }
    if (api == nullptr) {
        impl_->release_all();
        set_error("Unsupported onnxruntime.dll C API version");
        return false;
    }
    impl_->api = api;
    impl_->api_version = chosen_version;

    auto consume_status = [api](OrtStatus* st, std::string& out_msg) -> bool {
        if (st == nullptr) {
            return true;
        }
        const char* raw = api->GetErrorMessage(st);
        out_msg = (raw != nullptr) ? std::string(raw) : std::string("Unknown ONNX Runtime error");
        api->ReleaseStatus(st);
        return false;
    };

    std::string ort_err;
    if (!consume_status(
            api->CreateEnv(ORT_LOGGING_LEVEL_WARNING, "betteram_neural_sing", &impl_->env),
            ort_err)) {
        impl_->release_all();
        set_error("OrtApi::CreateEnv failed: " + ort_err);
        return false;
    }

    const std::wstring model_path_w = model_path.wstring();

    auto try_create_session = [&](bool use_dml, std::string& stage_err) -> bool {
        OrtSessionOptions* opts = nullptr;
        if (!consume_status(api->CreateSessionOptions(&opts), stage_err)) {
            return false;
        }

        auto release_opts = [&]() {
            if (opts != nullptr) {
                api->ReleaseSessionOptions(opts);
                opts = nullptr;
            }
        };

        if (!consume_status(api->SetSessionGraphOptimizationLevel(opts, ORT_ENABLE_ALL), stage_err)) {
            release_opts();
            return false;
        }

        if (use_dml) {
            // DirectML requires memory pattern disabled and sequential execution.
            if (!consume_status(api->DisableMemPattern(opts), stage_err) ||
                !consume_status(api->SetSessionExecutionMode(opts, ORT_SEQUENTIAL), stage_err)) {
                release_opts();
                return false;
            }

            const void* dml_api_void = nullptr;
            OrtStatus* ep_st = api->GetExecutionProviderApi("DML", chosen_version, &dml_api_void);
            if (ep_st != nullptr || dml_api_void == nullptr) {
                consume_status(ep_st, stage_err);
                release_opts();
                return false;
            }

            const auto* dml_api = static_cast<const OrtDmlApi*>(dml_api_void);
            if (dml_api->SessionOptionsAppendExecutionProvider_DML == nullptr) {
                stage_err = "OrtDmlApi::SessionOptionsAppendExecutionProvider_DML is null";
                release_opts();
                return false;
            }

            if (!consume_status(dml_api->SessionOptionsAppendExecutionProvider_DML(opts, 0), stage_err)) {
                release_opts();
                return false;
            }
        } else {
            const unsigned int hw = std::max(1u, std::thread::hardware_concurrency());
            const int intra_threads = static_cast<int>(std::clamp(hw / 2u, 1u, 4u));
            OrtStatus* th_st = api->SetIntraOpNumThreads(opts, intra_threads);
            if (th_st != nullptr) {
                api->ReleaseStatus(th_st);
            }
            OrtStatus* mode_st = api->SetSessionExecutionMode(opts, ORT_SEQUENTIAL);
            if (mode_st != nullptr) {
                api->ReleaseStatus(mode_st);
            }
        }

        OrtSession* sess = nullptr;
        const bool ok = consume_status(
            api->CreateSession(impl_->env, model_path_w.c_str(), opts, &sess),
            stage_err);
        release_opts();
        if (!ok || sess == nullptr) {
            return false;
        }
        impl_->session = sess;
        return true;
    };

    std::string dml_err;
    if (try_create_session(true, dml_err)) {
        impl_->is_gpu = true;
        impl_->provider_name = "DirectML GPU";
    } else {
        std::string cpu_err;
        if (!try_create_session(false, cpu_err)) {
            impl_->release_all();
            set_error("Failed to create ONNX session (DML: " + dml_err + "; CPU: " + cpu_err + ")");
            return false;
        }
        impl_->is_gpu = false;
        impl_->provider_name = "CPU";
    }

    if (!consume_status(
            api->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &impl_->mem_info),
            ort_err)) {
        impl_->release_all();
        set_error("CreateCpuMemoryInfo failed: " + ort_err);
        return false;
    }

    // Dynamically inspect input/output tensor names (defaults to "input" / "output").
    OrtAllocator* allocator = nullptr;
    OrtStatus* alloc_st = api->GetAllocatorWithDefaultOptions(&allocator);
    if (alloc_st == nullptr && allocator != nullptr) {
        std::size_t in_count = 0u;
        OrtStatus* ic_st = api->SessionGetInputCount(impl_->session, &in_count);
        if (ic_st == nullptr && in_count > 0u) {
            char* name_ptr = nullptr;
            OrtStatus* nm_st = api->SessionGetInputName(impl_->session, 0u, allocator, &name_ptr);
            if (nm_st == nullptr && name_ptr != nullptr) {
                impl_->input_name = name_ptr;
                OrtStatus* free_st = api->AllocatorFree(allocator, name_ptr);
                if (free_st != nullptr) {
                    api->ReleaseStatus(free_st);
                }
            } else if (nm_st != nullptr) {
                api->ReleaseStatus(nm_st);
            }
        } else if (ic_st != nullptr) {
            api->ReleaseStatus(ic_st);
        }

        std::size_t out_count = 0u;
        OrtStatus* oc_st = api->SessionGetOutputCount(impl_->session, &out_count);
        if (oc_st == nullptr && out_count > 0u) {
            char* name_ptr = nullptr;
            OrtStatus* nm_st = api->SessionGetOutputName(impl_->session, 0u, allocator, &name_ptr);
            if (nm_st == nullptr && name_ptr != nullptr) {
                impl_->output_name = name_ptr;
                OrtStatus* free_st = api->AllocatorFree(allocator, name_ptr);
                if (free_st != nullptr) {
                    api->ReleaseStatus(free_st);
                }
            } else if (nm_st != nullptr) {
                api->ReleaseStatus(nm_st);
            }
        } else if (oc_st != nullptr) {
            api->ReleaseStatus(oc_st);
        }
    } else if (alloc_st != nullptr) {
        api->ReleaseStatus(alloc_st);
    }

    impl_->loaded = true;
    return true;
#endif
}

void OnnxDirectMlVocalModel::unload() noexcept {
    if (!impl_) {
        return;
    }
    std::lock_guard<std::mutex> lock(impl_->run_mutex);
    impl_->release_all();
}

bool OnnxDirectMlVocalModel::is_loaded() const noexcept {
    return impl_ && impl_->loaded;
}

bool OnnxDirectMlVocalModel::run(const float* in_spec, float* out_spec) {
    if (!impl_ || in_spec == nullptr || out_spec == nullptr) {
        return false;
    }
#if !defined(_WIN32)
    return false;
#else
    std::lock_guard<std::mutex> lock(impl_->run_mutex);
    if (!impl_->loaded || impl_->api == nullptr || impl_->session == nullptr || impl_->mem_info == nullptr) {
        return false;
    }

    const OrtApi* api = impl_->api;
    const std::array<std::int64_t, 4> shape{
        1,
        4,
        static_cast<std::int64_t>(impl_->spec.bins),
        static_cast<std::int64_t>(impl_->spec.frames),
    };
    const std::size_t expected_elems = impl_->spec.tensor_elements();
    const std::size_t byte_len = expected_elems * sizeof(float);

    OrtValue* input_val = nullptr;
    OrtValue* output_val = nullptr;

    auto cleanup = [&]() {
        if (output_val != nullptr) {
            api->ReleaseValue(output_val);
            output_val = nullptr;
        }
        if (input_val != nullptr) {
            api->ReleaseValue(input_val);
            input_val = nullptr;
        }
    };

    OrtStatus* st = api->CreateTensorWithDataAsOrtValue(
        impl_->mem_info,
        const_cast<float*>(in_spec),
        byte_len,
        shape.data(),
        shape.size(),
        ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT,
        &input_val);
    if (st != nullptr || input_val == nullptr) {
        if (st != nullptr) {
            api->ReleaseStatus(st);
        }
        cleanup();
        return false;
    }

    const char* input_names[1] = {impl_->input_name.c_str()};
    const char* output_names[1] = {impl_->output_name.c_str()};

    st = api->Run(
        impl_->session,
        nullptr,
        input_names,
        &input_val,
        1u,
        output_names,
        1u,
        &output_val);
    if (st != nullptr || output_val == nullptr) {
        if (st != nullptr) {
            api->ReleaseStatus(st);
        }
        cleanup();
        return false;
    }

    OrtTensorTypeAndShapeInfo* shape_info = nullptr;
    std::size_t out_elems = expected_elems;
    OrtStatus* si_st = api->GetTensorTypeAndShape(output_val, &shape_info);
    if (si_st == nullptr && shape_info != nullptr) {
        OrtStatus* cnt_st = api->GetTensorShapeElementCount(shape_info, &out_elems);
        if (cnt_st != nullptr) {
            api->ReleaseStatus(cnt_st);
            out_elems = expected_elems;
        }
        api->ReleaseTensorTypeAndShapeInfo(shape_info);
    } else if (si_st != nullptr) {
        api->ReleaseStatus(si_st);
    }

    void* raw_out = nullptr;
    st = api->GetTensorMutableData(output_val, &raw_out);
    if (st != nullptr || raw_out == nullptr) {
        if (st != nullptr) {
            api->ReleaseStatus(st);
        }
        cleanup();
        return false;
    }

    const std::size_t copy_elems = std::min(expected_elems, out_elems);
    std::memcpy(out_spec, raw_out, copy_elems * sizeof(float));
    if (copy_elems < expected_elems) {
        std::memset(out_spec + copy_elems, 0, (expected_elems - copy_elems) * sizeof(float));
    }

    cleanup();
    return true;
#endif
}

const NeuralSingModelSpec& OnnxDirectMlVocalModel::spec() const noexcept {
    return impl_->spec;
}

std::string OnnxDirectMlVocalModel::provider_name() const {
    return impl_ ? impl_->provider_name : std::string("Unloaded");
}

bool OnnxDirectMlVocalModel::is_gpu() const noexcept {
    return impl_ && impl_->is_gpu;
}

// ============================================================================
// 6. KaraokePitchShifter Implementation
// ============================================================================

struct KaraokePitchShifter::Impl {
    static constexpr std::size_t kChunkFrames = 1024u;

    signalsmith::stretch::SignalsmithStretch<float> stretch;
    std::uint32_t configured_rate{0u};
    int active_semitones{0};
    float wet_mix{0.0f};
    float ramp_step{0.001f};
    std::array<float, kChunkFrames> in_l{};
    std::array<float, kChunkFrames> in_r{};
    std::array<float, kChunkFrames> out_l{};
    std::array<float, kChunkFrames> out_r{};

    void ensure_configured(std::uint32_t sample_rate_hz) {
        const std::uint32_t safe_rate = std::clamp(sample_rate_hz, 8000u, 384000u);
        if (configured_rate == safe_rate) {
            return;
        }
        signalsmith_preset_default(stretch, safe_rate);
        configured_rate = safe_rate;
        active_semitones = 0;
        wet_mix = 0.0f;
        // 25 ms click-free toggle ramp.
        const float ramp_samples = std::max(64.0f, static_cast<float>(safe_rate) * 0.025f);
        ramp_step = 1.0f / ramp_samples;
    }
};

KaraokePitchShifter::KaraokePitchShifter() : impl_(std::make_unique<Impl>()) {}

KaraokePitchShifter::~KaraokePitchShifter() = default;

KaraokePitchShifter::KaraokePitchShifter(KaraokePitchShifter&&) noexcept = default;
KaraokePitchShifter& KaraokePitchShifter::operator=(KaraokePitchShifter&&) noexcept = default;

void KaraokePitchShifter::prepare(std::uint32_t sample_rate_hz) {
    if (!impl_) {
        return;
    }
    impl_->ensure_configured(sample_rate_hz);
}

void KaraokePitchShifter::reset() noexcept {
    if (!impl_) {
        return;
    }
    if (impl_->configured_rate != 0u) {
        try {
            signalsmith_reset(impl_->stretch);
        } catch (...) {
        }
    }
    impl_->active_semitones = 0;
    impl_->wet_mix = 0.0f;
}

int KaraokePitchShifter::latency_samples() const noexcept {
    if (!impl_ || impl_->configured_rate == 0u) {
        return 0;
    }
    return signalsmith_total_latency(impl_->stretch);
}

bool KaraokePitchShifter::is_bypassed() const noexcept {
    if (!impl_) {
        return true;
    }
    return impl_->active_semitones == 0 && impl_->wet_mix <= 0.0f;
}

void KaraokePitchShifter::process_stereo_f32(
    float* interleaved_lr,
    std::size_t frames,
    std::uint32_t sample_rate_hz,
    int pitch_semitones) noexcept {
    if (!impl_ || interleaved_lr == nullptr || frames == 0u) {
        return;
    }

    const int clamped_semi = std::clamp(pitch_semitones, -12, 12);

    // 100% zero-copy bypass when pitch is 0 and transition ramp has settled.
    if (clamped_semi == 0 && impl_->wet_mix <= 0.0f) {
        impl_->active_semitones = 0;
        return;
    }

    try {
        impl_->ensure_configured(sample_rate_hz);

        if (clamped_semi != 0) {
            if (impl_->wet_mix <= 0.0f && impl_->active_semitones == 0) {
                signalsmith_reset(impl_->stretch);
            }
            if (impl_->active_semitones != clamped_semi) {
                signalsmith_set_semitones(impl_->stretch, static_cast<float>(clamped_semi));
                impl_->active_semitones = clamped_semi;
            }
        }

        const float target_wet = (clamped_semi != 0) ? 1.0f : 0.0f;
        float* in_ptrs[2] = {impl_->in_l.data(), impl_->in_r.data()};
        float* out_ptrs[2] = {impl_->out_l.data(), impl_->out_r.data()};

        std::size_t offset = 0u;
        while (offset < frames) {
            const std::size_t chunk = std::min(Impl::kChunkFrames, frames - offset);
            float* block = interleaved_lr + offset * 2u;

            for (std::size_t i = 0u; i < chunk; ++i) {
                impl_->in_l[i] = block[2u * i];
                impl_->in_r[i] = block[2u * i + 1u];
            }

            signalsmith_process_planar(impl_->stretch, in_ptrs, out_ptrs, static_cast<int>(chunk));

            for (std::size_t i = 0u; i < chunk; ++i) {
                if (impl_->wet_mix < target_wet) {
                    impl_->wet_mix = std::min(target_wet, impl_->wet_mix + impl_->ramp_step);
                } else if (impl_->wet_mix > target_wet) {
                    impl_->wet_mix = std::max(target_wet, impl_->wet_mix - impl_->ramp_step);
                }

                if (impl_->wet_mix >= 1.0f) {
                    block[2u * i] = impl_->out_l[i];
                    block[2u * i + 1u] = impl_->out_r[i];
                } else if (impl_->wet_mix > 0.0f) {
                    const float w = 0.5f * (1.0f - std::cos(kPiF * impl_->wet_mix));
                    const float dry_w = 1.0f - w;
                    block[2u * i] = dry_w * impl_->in_l[i] + w * impl_->out_l[i];
                    block[2u * i + 1u] = dry_w * impl_->in_r[i] + w * impl_->out_r[i];
                }
            }

            offset += chunk;
        }

        if (clamped_semi == 0 && impl_->wet_mix <= 0.0f) {
            impl_->active_semitones = 0;
        }
    } catch (...) {
        // Real-time safety: never throw out of audio callback.
    }
}

// ============================================================================
// 7. NeuralSingStream Implementation (Hybrid Lock-Free Streaming Separator)
// ============================================================================

struct NeuralSingStream::Impl {
    // 1048576 frames ~= 5.46 s at 192 kHz / 21.8 s at 48 kHz (power-of-2 lock-free rings).
    static constexpr std::size_t kRingCapacityFrames = 1048576u;
    static constexpr std::size_t kCrossfadeOverlap44k = 2048u;
    static constexpr std::size_t kRightLookahead44k = 4096u;

    SpscFrameRing<StereoFrame, kRingCapacityFrames> in_ring;
    SpscFrameRing<StemStereoFrame, kRingCapacityFrames> out_ring;

    // Audio-thread-only DSP state
    InstantThreeBandVocalEstimator instant_dsp;
    KaraokePitchShifter pitch_shifter;
    std::uint32_t audio_sample_rate{0u};
    std::uint32_t audio_stream_gen{1u};
    bool was_enabled{false};
    bool was_neural_requested{false};
    bool neural_primed{false};
    float neural_blend{0.0f};
    float enabled_blend{0.0f};
    float silence_gate{1.0f};
    float smooth_vocal_gain{0.15f};
    float smooth_inst_gain{1.0f};
    float vir_voc_env{0.0f};
    float vir_inst_env{0.0f};
    float vir_gate_gain{1.0f};
    std::size_t silent_input_frames{0u};
    bool have_last_audio_tp{false};
    std::chrono::steady_clock::time_point last_audio_call_tp{};
    StemStereoFrame last_neural_stem{};

    // Lock-free audio -> worker atomic channels
    std::atomic<std::uint32_t> shared_sample_rate{44100u};
    std::atomic<bool> neural_requested{false};
    std::atomic<bool> acapella_cleanup_requested{false};
    std::atomic<bool> model_available{false};
    std::atomic<bool> neural_active_flag{false};
    std::atomic<std::uint64_t> reset_generation{0u};
    std::atomic<std::uint32_t> latest_stream_gen{1u};
    std::atomic<std::uint64_t> windows_processed{0u};
    std::atomic<std::uint64_t> underrun_count{0u};
    std::atomic<float> last_inference_ms{0.0f};

    // Control-plane & worker synchronization (never locked on audio thread)
    mutable std::mutex control_mutex;
    std::condition_variable worker_cv;
    mutable std::mutex wait_mutex;
    mutable std::condition_variable wait_cv;
    std::shared_ptr<INeuralVocalModel> active_model;
    std::string cached_provider{"Instant DSP"};
    std::string cached_model_name;
    bool cached_is_gpu{false};
    bool stop_requested{false};
    std::thread worker_thread;

    Impl() {
        instant_dsp.configure(48000u);
        worker_thread = std::thread(&Impl::worker_loop, this);
    }

    ~Impl() {
        {
            std::lock_guard<std::mutex> lock(control_mutex);
            stop_requested = true;
        }
        worker_cv.notify_all();
        if (worker_thread.joinable()) {
            worker_thread.join();
        }
    }

    void worker_loop() {
        MdxStft stft;
        StereoResampler in_resampler(44100u, 44100u);
        StereoResampler out_resampler_voc(44100u, 44100u);
        StereoResampler out_resampler_inst(44100u, 44100u);

        std::shared_ptr<INeuralVocalModel> local_model;
        std::uint32_t local_host_rate = 44100u;
        std::uint64_t local_reset_gen = 0u;
        std::uint32_t local_stream_gen = 0u;
        bool configured_for_model = false;
        bool primed_first_hop = false;

        std::size_t chunk_len = 0u;
        std::size_t hop_44k = 17640u;
        std::size_t right_margin = kRightLookahead44k;
        std::size_t xfade_len = kCrossfadeOverlap44k;

        std::vector<float> history_l;
        std::vector<float> history_r;
        std::vector<float> in_tensor;
        std::vector<float> out_tensor;
        std::vector<float> pred_l;
        std::vector<float> pred_r;
        std::vector<StemStereoFrame> prev_tail;

        std::vector<StereoFrame> pull_buf(4096u);
        std::vector<float> pull_interleaved;
        std::vector<float> resampled_in_44k;
        std::vector<float> pending_44k_lr;
        std::size_t pending_read_frames = 0u;

        std::vector<float> hop_voc_44k_lr;
        std::vector<float> hop_inst_44k_lr;
        std::vector<float> hop_voc_host_lr;
        std::vector<float> hop_inst_host_lr;
        std::vector<StemStereoFrame> out_stems;

        auto reset_history_buffers = [&]() {
            pending_44k_lr.clear();
            pending_read_frames = 0u;
            primed_first_hop = false;
            in_resampler.reset();
            out_resampler_voc.reset();
            out_resampler_inst.reset();
            std::fill(history_l.begin(), history_l.end(), 0.0f);
            std::fill(history_r.begin(), history_r.end(), 0.0f);
            std::fill(prev_tail.begin(), prev_tail.end(), StemStereoFrame{});
        };

        auto reset_worker_state = [&](const std::shared_ptr<INeuralVocalModel>& model,
                                      std::uint32_t host_rate) {
            pending_44k_lr.clear();
            pending_read_frames = 0u;
            primed_first_hop = false;

            local_host_rate = std::max(8000u, host_rate);
            if (model) {
                const NeuralSingModelSpec& spec = model->spec();
                stft.configure(spec);
                in_resampler.configure(local_host_rate, spec.model_rate);
                out_resampler_voc.configure(spec.model_rate, local_host_rate);
                out_resampler_inst.configure(spec.model_rate, local_host_rate);

                chunk_len = spec.chunk_samples();
                // Snap hop_44k to an exact integer multiple of spec.fft_hop so steady-state hops
                // reuse >92% of prior STFT frames bit-exactly (13x faster CPU STFT!).
                const std::size_t raw_hop = std::max<std::size_t>(
                    4096u,
                    static_cast<std::size_t>(std::llround(
                        spec.hop_seconds * static_cast<double>(spec.model_rate))));
                const std::size_t fft_hop_sz = std::max<std::size_t>(1u, static_cast<std::size_t>(spec.fft_hop));
                const std::size_t hop_mult = std::max<std::size_t>(1u, (raw_hop + fft_hop_sz / 2u) / fft_hop_sz);
                hop_44k = hop_mult * fft_hop_sz;
                right_margin = std::max<std::size_t>(
                    kRightLookahead44k,
                    static_cast<std::size_t>(spec.fft_size / 2u));
                xfade_len = std::min<std::size_t>(kCrossfadeOverlap44k, std::min(hop_44k / 2u, right_margin));

                history_l.assign(chunk_len, 0.0f);
                history_r.assign(chunk_len, 0.0f);
                in_tensor.assign(spec.tensor_elements(), 0.0f);
                out_tensor.assign(spec.tensor_elements(), 0.0f);
                pred_l.assign(chunk_len, 0.0f);
                pred_r.assign(chunk_len, 0.0f);
                prev_tail.assign(xfade_len, StemStereoFrame{});
                configured_for_model = true;
            } else {
                configured_for_model = false;
            }
        };

        for (;;) {
            std::shared_ptr<INeuralVocalModel> desired_model;
            bool should_stop = false;
            {
                std::unique_lock<std::mutex> lock(control_mutex);
                should_stop = stop_requested;
                desired_model = active_model;
                if (!should_stop &&
                    (!desired_model || !neural_requested.load(std::memory_order_acquire) ||
                     in_ring.available_read() == 0u)) {
                    worker_cv.wait_for(lock, std::chrono::milliseconds(2), [&]() {
                        return stop_requested ||
                               (active_model != desired_model) ||
                               (active_model != nullptr &&
                                neural_requested.load(std::memory_order_acquire) &&
                                in_ring.available_read() > 0u);
                    });
                    should_stop = stop_requested;
                    desired_model = active_model;
                }
            }
            if (should_stop) {
                break;
            }

            const std::uint32_t host_rate = shared_sample_rate.load(std::memory_order_acquire);
            const std::uint64_t reset_gen = reset_generation.load(std::memory_order_acquire);

            if (desired_model != local_model ||
                host_rate != local_host_rate ||
                reset_gen != local_reset_gen) {
                local_model = desired_model;
                local_reset_gen = reset_gen;
                reset_worker_state(local_model, host_rate);
            }

            if (!local_model || !configured_for_model || !neural_requested.load(std::memory_order_acquire)) {
                continue;
            }

            // Drain available input frames from lock-free ring and resample to model rate.
            // Each frame carries its audio-thread stream generation tag so stale frames from
            // prior sessions are dropped deterministically with zero TOCTOU race.
            const std::uint32_t target_stream_gen = latest_stream_gen.load(std::memory_order_acquire);
            while (in_ring.available_read() > 0u) {
                const std::size_t got = in_ring.pop(pull_buf.data(), pull_buf.size());
                if (got == 0u) {
                    break;
                }
                pull_interleaved.clear();
                pull_interleaved.reserve(got * 2u);
                for (std::size_t i = 0u; i < got; ++i) {
                    const StereoFrame& f = pull_buf[i];
                    if (f.gen < target_stream_gen) {
                        continue;
                    }
                    if (f.gen != local_stream_gen) {
                        if (!pull_interleaved.empty()) {
                            pull_interleaved.clear();
                        }
                        local_stream_gen = f.gen;
                        reset_history_buffers();
                    }
                    pull_interleaved.push_back(f.l);
                    pull_interleaved.push_back(f.r);
                }
                const std::size_t valid_frames = pull_interleaved.size() / 2u;
                if (valid_frames == 0u) {
                    continue;
                }
                const std::size_t n44 = in_resampler.process(
                    pull_interleaved.data(),
                    valid_frames,
                    resampled_in_44k);
                if (n44 > 0u) {
                    pending_44k_lr.insert(
                        pending_44k_lr.end(),
                        resampled_in_44k.begin(),
                        resampled_in_44k.begin() + static_cast<std::ptrdiff_t>(n44 * 2u));
                }
            }

            // Run neural hops whenever enough 44.1 kHz samples have accumulated.
            for (;;) {
                if (reset_generation.load(std::memory_order_acquire) != local_reset_gen) {
                    break;
                }
                const std::size_t total_pending_frames = pending_44k_lr.size() / 2u;
                const std::size_t avail_frames =
                    (total_pending_frames > pending_read_frames)
                        ? (total_pending_frames - pending_read_frames)
                        : 0u;
                const std::size_t needed = primed_first_hop ? hop_44k : (hop_44k + right_margin);
                if (avail_frames < needed) {
                    break;
                }

                // Shift rolling history window left by `needed` samples and append new samples.
                if (needed < chunk_len) {
                    const std::size_t keep = chunk_len - needed;
                    std::memmove(history_l.data(), history_l.data() + needed, keep * sizeof(float));
                    std::memmove(history_r.data(), history_r.data() + needed, keep * sizeof(float));
                }
                const std::size_t copy_count = std::min(needed, chunk_len);
                const std::size_t dst_start = chunk_len - copy_count;
                const std::size_t src_skip = needed - copy_count;
                const float* src_lr = pending_44k_lr.data() + (pending_read_frames + src_skip) * 2u;
                for (std::size_t i = 0u; i < copy_count; ++i) {
                    history_l[dst_start + i] = src_lr[2u * i];
                    history_r[dst_start + i] = src_lr[2u * i + 1u];
                }
                pending_read_frames += needed;
                if (pending_read_frames >= 32768u) {
                    pending_44k_lr.erase(
                        pending_44k_lr.begin(),
                        pending_44k_lr.begin() + static_cast<std::ptrdiff_t>(pending_read_frames * 2u));
                    pending_read_frames = 0u;
                }

                const NeuralSingModelSpec& spec = local_model->spec();
                const auto t0 = std::chrono::steady_clock::now();

                const std::size_t fft_hop_sz = std::max<std::size_t>(1u, static_cast<std::size_t>(spec.fft_hop));
                const std::size_t shift_frames =
                    (primed_first_hop && (needed % fft_hop_sz) == 0u) ? (needed / fft_hop_sz) : 0u;
                stft.forward_planar_shifted(
                    history_l.data(),
                    history_r.data(),
                    chunk_len,
                    in_tensor.data(),
                    shift_frames);
                if (spec.cleared_low_bins > 0u) {
                    const std::size_t plane_sz =
                        static_cast<std::size_t>(spec.bins) * static_cast<std::size_t>(spec.frames);
                    const std::size_t cb = std::min<std::size_t>(spec.cleared_low_bins, spec.bins);
                    for (std::size_t c = 0u; c < 4u; ++c) {
                        std::fill_n(in_tensor.data() + c * plane_sz, cb * spec.frames, 0.0f);
                    }
                }
                const bool ok = local_model->run(in_tensor.data(), out_tensor.data());
                const std::size_t base = chunk_len - right_margin - hop_44k;
                const std::size_t out_slice_end = std::min(chunk_len, base + hop_44k + xfade_len);
                if (ok) {
                    const bool acapella_clean = acapella_cleanup_requested.load(std::memory_order_relaxed);
                    // In AI Acapella / Vocal Isolate mode, apply a zero-phase frequency-aware Wiener
                    // beat-crush mask + zero-phase 100 Hz sub-vocal cut (smooth cosine roll-in 100..125 Hz)
                    // strictly over the active output STFT frame slice (~20 frames vs 256 -> 12x faster!).
                    std::uint32_t out_clear_bins = spec.cleared_low_bins;
                    if (spec.outputs_vocals && acapella_clean) {
                        const std::size_t n_fft = static_cast<std::size_t>(spec.fft_size);
                        const std::size_t pad = n_fft / 2u;
                        const std::size_t num_frames = static_cast<std::size_t>(spec.frames);
                        const std::size_t num_bins = static_cast<std::size_t>(spec.bins);
                        const std::size_t plane_sz = num_bins * num_frames;
                        const std::size_t t_start =
                            (pad + base > n_fft) ? ((pad + base - n_fft) / fft_hop_sz) : 0u;
                        const std::size_t t_end =
                            std::min<std::size_t>(num_frames, ((pad + out_slice_end) / fft_hop_sz) + 1u);

                        const double bin_hz = static_cast<double>(spec.model_rate) / static_cast<double>(spec.fft_size);
                        const std::size_t sub_cut_bin = std::min<std::size_t>(
                            num_bins, static_cast<std::size_t>(std::floor(100.0 / bin_hz)));
                        const std::size_t sub_roll_end = std::min<std::size_t>(
                            num_bins, static_cast<std::size_t>(std::ceil(125.0 / bin_hz)));
                        const std::size_t low_mid_bin = std::min<std::size_t>(
                            num_bins, static_cast<std::size_t>(std::ceil(165.0 / bin_hz)));
                        const std::size_t hi_voc_bin = std::min<std::size_t>(
                            num_bins, static_cast<std::size_t>(std::ceil(4600.0 / bin_hz)));
                        out_clear_bins = std::max(out_clear_bins, static_cast<std::uint32_t>(sub_cut_bin));

                        const float comp_w = spec.compensate;
                        for (std::size_t ch = 0u; ch < 2u; ++ch) {
                            const std::size_t re_off = (ch * 2u) * plane_sz;
                            const std::size_t im_off = (ch * 2u + 1u) * plane_sz;
                            for (std::size_t b = sub_cut_bin; b < num_bins; ++b) {
                                float alpha = 0.48f; // Core vocal band (165..4600 Hz): natural, zero artifacts
                                if (b < low_mid_bin || b > hi_voc_bin) {
                                    alpha = 1.15f; // Low drum thump & hi-hat/cymbal band: strong beat crush
                                }
                                float sub_taper = 1.0f;
                                if (b < sub_roll_end && sub_roll_end > sub_cut_bin) {
                                    const float u = static_cast<float>(b - sub_cut_bin) /
                                                    static_cast<float>(sub_roll_end - sub_cut_bin);
                                    sub_taper = 0.5f * (1.0f - std::cos(kPiF * u));
                                }
                                const std::size_t row = b * num_frames;
                                for (std::size_t t = t_start; t < t_end; ++t) {
                                    const std::size_t k = row + t;
                                    const float vr = out_tensor[re_off + k] * comp_w;
                                    const float vi = out_tensor[im_off + k] * comp_w;
                                    const float ir = in_tensor[re_off + k] - vr;
                                    const float ii = in_tensor[im_off + k] - vi;
                                    const float v2 = vr * vr + vi * vi;
                                    const float i2 = ir * ir + ii * ii;
                                    const float w = (v2 / (v2 + alpha * i2 + 1e-10f)) * sub_taper;
                                    out_tensor[re_off + k] *= w;
                                    out_tensor[im_off + k] *= w;
                                }
                            }
                        }
                    }
                    stft.inverse_planar_range(
                        out_tensor.data(),
                        pred_l.data(),
                        pred_r.data(),
                        chunk_len,
                        base,
                        out_slice_end,
                        out_clear_bins);
                }

                const auto t1 = std::chrono::steady_clock::now();
                const float elapsed_ms =
                    std::chrono::duration<float, std::milli>(t1 - t0).count();
                last_inference_ms.store(elapsed_ms, std::memory_order_relaxed);

                if (!ok) {
                    break;
                }

                // Extract phase-aligned hop `[base .. base + hop_44k)` and save lookahead tail
                // `[base + hop_44k .. base + hop_44k + xfade_len)` for zero-click next hop OLA.
                const float comp = spec.compensate;

                auto compute_stem = [&](std::size_t idx) noexcept -> StemStereoFrame {
                    const float ml = history_l[idx];
                    const float mr = history_r[idx];
                    const float pl = pred_l[idx] * comp;
                    const float pr = pred_r[idx] * comp;
                    if (spec.outputs_vocals) {
                        return StemStereoFrame{pl, pr, ml - pl, mr - pr};
                    }
                    return StemStereoFrame{ml - pl, mr - pr, pl, pr};
                };

                hop_voc_44k_lr.resize(hop_44k * 2u);
                hop_inst_44k_lr.resize(hop_44k * 2u);

                for (std::size_t i = 0u; i < hop_44k; ++i) {
                    StemStereoFrame cur = compute_stem(base + i);
                    if (primed_first_hop && i < xfade_len) {
                        const float alpha =
                            0.5f * (1.0f - std::cos(kPiF * (static_cast<float>(i) + 0.5f) /
                                                    static_cast<float>(xfade_len)));
                        const float inv_a = 1.0f - alpha;
                        const StemStereoFrame& prev = prev_tail[i];
                        cur.voc_l = inv_a * prev.voc_l + alpha * cur.voc_l;
                        cur.voc_r = inv_a * prev.voc_r + alpha * cur.voc_r;
                        cur.inst_l = inv_a * prev.inst_l + alpha * cur.inst_l;
                        cur.inst_r = inv_a * prev.inst_r + alpha * cur.inst_r;
                    }
                    hop_voc_44k_lr[2u * i] = cur.voc_l;
                    hop_voc_44k_lr[2u * i + 1u] = cur.voc_r;
                    hop_inst_44k_lr[2u * i] = cur.inst_l;
                    hop_inst_44k_lr[2u * i + 1u] = cur.inst_r;
                }

                for (std::size_t i = 0u; i < xfade_len; ++i) {
                    prev_tail[i] = compute_stem(base + hop_44k + i);
                }
                primed_first_hop = true;

                // Resample stems back to host rate (zero-copy memcpy when host_rate == 44100).
                const std::size_t n_voc = out_resampler_voc.process(
                    hop_voc_44k_lr.data(),
                    hop_44k,
                    hop_voc_host_lr);
                const std::size_t n_inst = out_resampler_inst.process(
                    hop_inst_44k_lr.data(),
                    hop_44k,
                    hop_inst_host_lr);
                const std::size_t emit_frames = std::min(n_voc, n_inst);

                if (emit_frames > 0u) {
                    out_stems.resize(emit_frames);
                    for (std::size_t i = 0u; i < emit_frames; ++i) {
                        out_stems[i] = StemStereoFrame{
                            hop_voc_host_lr[2u * i],
                            hop_voc_host_lr[2u * i + 1u],
                            hop_inst_host_lr[2u * i],
                            hop_inst_host_lr[2u * i + 1u],
                        };
                    }

                    std::size_t pushed = 0u;
                    while (pushed < emit_frames) {
                        const std::size_t wrote = out_ring.push(
                            out_stems.data() + pushed,
                            emit_frames - pushed);
                        pushed += wrote;
                        if (pushed < emit_frames) {
                            if (reset_generation.load(std::memory_order_acquire) != local_reset_gen) {
                                break;
                            }
                            std::unique_lock<std::mutex> lock(control_mutex);
                            if (stop_requested) {
                                break;
                            }
                            worker_cv.wait_for(lock, std::chrono::milliseconds(2));
                        }
                    }
                }

                {
                    std::lock_guard<std::mutex> wlock(wait_mutex);
                    windows_processed.fetch_add(1u, std::memory_order_release);
                }
                wait_cv.notify_all();
            }
        }
    }
};

NeuralSingStream::NeuralSingStream() : impl_(std::make_unique<Impl>()) {}

NeuralSingStream::~NeuralSingStream() = default;

void NeuralSingStream::prepare(std::uint32_t sample_rate_hz) {
    if (!impl_) {
        return;
    }
    const std::uint32_t safe_rate = std::clamp(sample_rate_hz, 8000u, 384000u);
    impl_->audio_sample_rate = safe_rate;
    impl_->shared_sample_rate.store(safe_rate, std::memory_order_release);
    impl_->instant_dsp.configure(safe_rate);
    impl_->pitch_shifter.prepare(safe_rate);
}

void NeuralSingStream::reset() {
    if (!impl_) {
        return;
    }
    impl_->audio_stream_gen += 1u;
    impl_->latest_stream_gen.store(impl_->audio_stream_gen, std::memory_order_release);
    impl_->reset_generation.fetch_add(1u, std::memory_order_acq_rel);
    impl_->out_ring.clear_from_consumer();
    impl_->instant_dsp.reset();
    impl_->pitch_shifter.reset();
    impl_->neural_primed = false;
    impl_->neural_blend = 0.0f;
    impl_->enabled_blend = 0.0f;
    impl_->last_neural_stem = {};
    impl_->neural_active_flag.store(false, std::memory_order_release);
    impl_->worker_cv.notify_all();
}

void NeuralSingStream::set_model(std::shared_ptr<INeuralVocalModel> model) {
    if (!impl_) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(impl_->control_mutex);
        impl_->active_model = std::move(model);
        if (impl_->active_model) {
            impl_->cached_provider = impl_->active_model->provider_name();
            impl_->cached_is_gpu = impl_->active_model->is_gpu();
            impl_->cached_model_name =
                (impl_->active_model->spec().filename != nullptr)
                    ? std::string(impl_->active_model->spec().filename)
                    : std::string("custom-model");
            impl_->model_available.store(true, std::memory_order_release);
        } else {
            impl_->cached_provider = "Instant DSP";
            impl_->cached_is_gpu = false;
            impl_->cached_model_name.clear();
            impl_->model_available.store(false, std::memory_order_release);
        }
    }
    {
        std::lock_guard<std::mutex> wlock(impl_->wait_mutex);
        impl_->windows_processed.store(0u, std::memory_order_release);
    }
    impl_->last_inference_ms.store(0.0f, std::memory_order_relaxed);
    impl_->reset_generation.fetch_add(1u, std::memory_order_acq_rel);
    impl_->worker_cv.notify_all();
}

void NeuralSingStream::clear_model() {
    set_model(nullptr);
}

bool NeuralSingStream::load_model_from_disk(
    SingEngineMode mode,
    const std::filesystem::path& models_dir,
    std::string* error_out) {
    if (mode == SingEngineMode::InstantDsp) {
        clear_model();
        return true;
    }

    const NeuralSingModelSpec& spec = model_spec_for_mode(mode);
    const std::filesystem::path dir =
        models_dir.empty() ? OnnxDirectMlVocalModel::default_models_dir() : models_dir;
    const std::filesystem::path model_path = dir / spec.filename;

    auto model = std::make_shared<OnnxDirectMlVocalModel>();
    if (!model->load(model_path, spec, dir, error_out)) {
        return false;
    }
    set_model(std::move(model));
    return true;
}

void NeuralSingStream::notify_silence_or_pause() noexcept {
    if (!impl_) {
        return;
    }
    const bool had_buffered =
        impl_->neural_primed ||
        impl_->neural_blend > 0.0f ||
        impl_->out_ring.available_read() > 0u;
    if (had_buffered) {
        impl_->audio_stream_gen += 1u;
        impl_->latest_stream_gen.store(impl_->audio_stream_gen, std::memory_order_release);
        impl_->out_ring.clear_from_consumer();
        impl_->neural_primed = false;
        impl_->neural_blend = 0.0f;
        impl_->last_neural_stem = {};
        impl_->neural_active_flag.store(false, std::memory_order_release);
    }
    impl_->silence_gate = 0.0f;
    impl_->have_last_audio_tp = false;
}

void NeuralSingStream::process_stereo_f32(
    float* interleaved_lr,
    std::size_t frames,
    std::uint32_t sample_rate_hz,
    const NeuralSingParams& params) noexcept {
    if (!impl_ || interleaved_lr == nullptr || frames == 0u) {
        return;
    }

    const std::uint32_t safe_rate = std::clamp(sample_rate_hz, 8000u, 384000u);
    if (impl_->audio_sample_rate != safe_rate) {
        impl_->audio_sample_rate = safe_rate;
        impl_->audio_stream_gen += 1u;
        impl_->latest_stream_gen.store(impl_->audio_stream_gen, std::memory_order_release);
        impl_->shared_sample_rate.store(safe_rate, std::memory_order_release);
        impl_->instant_dsp.configure(safe_rate);
        impl_->neural_primed = false;
        impl_->neural_blend = 0.0f;
        impl_->silent_input_frames = 0u;
        impl_->silence_gate = 1.0f;
        impl_->out_ring.clear_from_consumer();
        impl_->reset_generation.fetch_add(1u, std::memory_order_acq_rel);
    }

    // Detect pause / seek wall-clock gaps (> 120 ms between audio callbacks) and flush delayed
    // neural buffers immediately so pre-pause audio never plays back on resume or pause tails.
    const auto now_tp = std::chrono::steady_clock::now();
    if (impl_->have_last_audio_tp) {
        const auto gap_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            now_tp - impl_->last_audio_call_tp).count();
        if (gap_ms > 120 && (impl_->neural_primed || impl_->out_ring.available_read() > 0u)) {
            impl_->audio_stream_gen += 1u;
            impl_->latest_stream_gen.store(impl_->audio_stream_gen, std::memory_order_release);
            impl_->out_ring.clear_from_consumer();
            impl_->neural_primed = false;
            impl_->neural_blend = 0.0f;
            impl_->last_neural_stem = {};
            impl_->neural_active_flag.store(false, std::memory_order_release);
        }
    }
    impl_->last_audio_call_tp = now_tp;
    impl_->have_last_audio_tp = true;

    // Detect silent input tails (e.g., Apple Music pause fade-out / between-tracks silence).
    float block_peak = 0.0f;
    for (std::size_t i = 0u; i < frames * 2u; ++i) {
        const float a = std::abs(interleaved_lr[i]);
        if (a > block_peak) {
            block_peak = a;
        }
    }
    const std::size_t silence_flush_threshold = std::max<std::size_t>(512u, safe_rate / 25u); // 40 ms
    if (block_peak < 1e-5f) {
        impl_->silent_input_frames += frames;
        if (impl_->silent_input_frames >= silence_flush_threshold) {
            if (impl_->neural_primed || impl_->out_ring.available_read() > 0u) {
                impl_->audio_stream_gen += 1u;
                impl_->latest_stream_gen.store(impl_->audio_stream_gen, std::memory_order_release);
                impl_->out_ring.clear_from_consumer();
                impl_->neural_primed = false;
                impl_->neural_blend = 0.0f;
                impl_->last_neural_stem = {};
                impl_->neural_active_flag.store(false, std::memory_order_release);
            }
            const float fade_step = 1.0f / std::max(32.0f, static_cast<float>(safe_rate) * 0.012f);
            for (std::size_t i = 0u; i < frames; ++i) {
                impl_->silence_gate = std::max(0.0f, impl_->silence_gate - fade_step);
                interleaved_lr[2u * i] *= impl_->silence_gate;
                interleaved_lr[2u * i + 1u] *= impl_->silence_gate;
            }
            return;
        }
    } else {
        impl_->silent_input_frames = 0u;
    }

    // Full bypass check when separation is disabled and ramp settled.
    if (!params.enabled && impl_->enabled_blend <= 0.0f) {
        if (impl_->was_neural_requested) {
            impl_->was_neural_requested = false;
            impl_->neural_requested.store(false, std::memory_order_release);
            impl_->neural_primed = false;
            impl_->neural_blend = 0.0f;
            impl_->out_ring.clear_from_consumer();
            impl_->neural_active_flag.store(false, std::memory_order_release);
        }
        impl_->was_enabled = false;
        impl_->pitch_shifter.process_stereo_f32(
            interleaved_lr,
            frames,
            safe_rate,
            params.pitch_semitones);
        return;
    }

    const bool want_neural =
        params.enabled &&
        (params.mode != SingEngineMode::InstantDsp) &&
        impl_->model_available.load(std::memory_order_acquire);

    if (want_neural != impl_->was_neural_requested) {
        impl_->was_neural_requested = want_neural;
        if (want_neural) {
            impl_->audio_stream_gen += 1u;
            impl_->latest_stream_gen.store(impl_->audio_stream_gen, std::memory_order_release);
            impl_->neural_primed = false;
            impl_->out_ring.clear_from_consumer();
        }
        impl_->neural_requested.store(want_neural, std::memory_order_release);
    }

    // Feed audio into lock-free worker ring when neural mode is active.
    if (want_neural) {
        const std::uint32_t cur_gen = impl_->audio_stream_gen;
        std::array<StereoFrame, 512u> batch{};
        std::size_t off = 0u;
        while (off < frames) {
            const std::size_t n = std::min(batch.size(), frames - off);
            const float* src = interleaved_lr + off * 2u;
            for (std::size_t i = 0u; i < n; ++i) {
                batch[i] = StereoFrame{src[2u * i], src[2u * i + 1u], cur_gen};
            }
            (void)impl_->in_ring.push(batch.data(), n);
            off += n;
        }

        // Wait for a ~420 ms jitter cushion (~1.65 hops at 0.255 s hop) before priming so
        // steady-state GPU inference (~75-110 ms) never underruns or drops back to Instant DSP.
        const std::size_t prime_cushion_frames = std::max<std::size_t>(
            frames,
            static_cast<std::size_t>(static_cast<double>(safe_rate) * 0.42));
        if (!impl_->neural_primed && impl_->out_ring.available_read() >= prime_cushion_frames) {
            impl_->neural_primed = true;
        }
    } else if (!impl_->neural_primed && impl_->out_ring.available_read() > 0u) {
        impl_->out_ring.clear_from_consumer();
    }

    const float fs_f = static_cast<float>(safe_rate);
    // 70 ms raised-cosine crossfade from instant preview into neural GPU stems.
    const float xfade_step = 1.0f / std::max(64.0f, fs_f * 0.070f);
    // 15 ms enable/disable & gain smoothing.
    const float enable_step = 1.0f / std::max(32.0f, fs_f * 0.015f);
    const float gate_step = 1.0f / std::max(32.0f, fs_f * 0.012f);
    const float gain_coeff = 1.0f - std::exp(-1.0f / std::max(16.0f, fs_f * 0.015f));

    const float target_vg = std::clamp(params.vocal_gain, 0.0f, 1.5f);
    const float target_ig = std::clamp(params.inst_gain, 0.0f, 1.5f);
    const float target_enable = params.enabled ? 1.0f : 0.0f;
    // CRITICAL: Keep acapella_mode ON regardless of vocal_gain so turning the Vocals slider
    // down below 35% NEVER turns off Wiener beat suppression or opens the pause gate!
    const bool acapella_mode = params.enabled && (target_ig < 0.15f);
    impl_->acapella_cleanup_requested.store(acapella_mode, std::memory_order_relaxed);
    const bool pure_acapella_no_beat_fallback =
        want_neural && acapella_mode;

    // Envelope coefficients for the Adaptive Vocal-to-Instrumental Ratio (VIR) gate in Acapella mode:
    // 5 ms fast attack (preserves consonants/breaths), 110 ms smooth release (silences beat-only breaks).
    const float env_atk = 1.0f - std::exp(-1.0f / std::max(8.0f, fs_f * 0.007f));
    const float env_rel = 1.0f - std::exp(-1.0f / std::max(32.0f, fs_f * 0.070f));
    const float vir_open_coeff = 1.0f - std::exp(-1.0f / std::max(8.0f, fs_f * 0.005f));
    const float vir_close_coeff = 1.0f - std::exp(-1.0f / std::max(64.0f, fs_f * 0.110f));

    if (!impl_->was_enabled && params.enabled) {
        impl_->smooth_vocal_gain = target_vg;
        impl_->smooth_inst_gain = target_ig;
    }
    impl_->was_enabled = params.enabled;

    bool block_had_underrun = false;
    for (std::size_t i = 0u; i < frames; ++i) {
        const float dry_l = interleaved_lr[2u * i];
        const float dry_r = interleaved_lr[2u * i + 1u];

        // Keep instant zero-latency estimator continuously warm.
        float inst_voc_l = 0.0f;
        float inst_voc_r = 0.0f;
        float inst_bg_l = 0.0f;
        float inst_bg_r = 0.0f;
        impl_->instant_dsp.split_sample(dry_l, dry_r, inst_voc_l, inst_voc_r, inst_bg_l, inst_bg_r);
        if (pure_acapella_no_beat_fallback) {
            // In pure Neural AI Acapella mode, NEVER let crude Mid/Side beat bleed through
            // during brief GPU warmup (~0.4s on track start) — stay studio-silent until neural locks in.
            inst_voc_l = 0.0f;
            inst_voc_r = 0.0f;
        }

        bool have_neural_sample = false;
        StemStereoFrame neural_stem = impl_->last_neural_stem;
        if (want_neural && impl_->neural_primed) {
            if (impl_->out_ring.pop_one(neural_stem)) {
                impl_->last_neural_stem = neural_stem;
                have_neural_sample = true;
            } else {
                block_had_underrun = true;
            }
        }

        if (have_neural_sample) {
            impl_->neural_blend = std::min(1.0f, impl_->neural_blend + xfade_step);
        } else {
            impl_->neural_blend = std::max(0.0f, impl_->neural_blend - xfade_step);
            if (impl_->neural_blend <= 0.0f) {
                impl_->neural_primed = false;
            }
        }

        // Smooth 60 ms raised-cosine crossfade between instant preview and pure neural stems.
        float voc_l = inst_voc_l;
        float voc_r = inst_voc_r;
        float bg_l = inst_bg_l;
        float bg_r = inst_bg_r;
        if (impl_->neural_blend >= 1.0f) {
            voc_l = neural_stem.voc_l;
            voc_r = neural_stem.voc_r;
            bg_l = neural_stem.inst_l;
            bg_r = neural_stem.inst_r;
        } else if (impl_->neural_blend > 0.0f) {
            const float w = 0.5f * (1.0f - std::cos(kPiF * impl_->neural_blend));
            const float inv_w = 1.0f - w;
            voc_l = inv_w * inst_voc_l + w * neural_stem.voc_l;
            voc_r = inv_w * inst_voc_r + w * neural_stem.voc_r;
            bg_l = inv_w * inst_bg_l + w * neural_stem.inst_l;
            bg_r = inv_w * inst_bg_r + w * neural_stem.inst_r;
        }

        impl_->smooth_vocal_gain += (target_vg - impl_->smooth_vocal_gain) * gain_coeff;
        impl_->smooth_inst_gain += (target_ig - impl_->smooth_inst_gain) * gain_coeff;

        // Adaptive Vocal-to-Instrumental Ratio (VIR) Activity Gate for AI Acapella:
        // When the singer pauses during an instrumental break, the beat/instrumental energy
        // dominates over faint residual vocal bleed -> gate smoothly closes (-36 dB) and snaps
        // back open in 6 ms the instant the singer starts the next phrase.
        float voc_gate = 1.0f;
        if (acapella_mode && impl_->neural_blend > 0.5f) {
            const float v_abs = 0.5f * (std::abs(voc_l) + std::abs(voc_r));
            const float b_abs = 0.5f * (std::abs(bg_l) + std::abs(bg_r));
            impl_->vir_voc_env += (v_abs - impl_->vir_voc_env) * (v_abs > impl_->vir_voc_env ? env_atk : env_rel);
            impl_->vir_inst_env += (b_abs - impl_->vir_inst_env) * (b_abs > impl_->vir_inst_env ? env_atk : env_rel);

            const float ratio = impl_->vir_voc_env / (impl_->vir_inst_env + 0.003f);
            float target_vir = 1.0f;
            if (impl_->vir_voc_env < 0.0028f) {
                target_vir = 0.0025f; // True studio-black silence floor (-52 dB)
            } else if (ratio < 0.26f) {
                // Smooth knee between ratio 0.10 (-52 dB) and 0.26 (0 dB)
                const float norm = std::clamp((ratio - 0.10f) / 0.16f, 0.0f, 1.0f);
                target_vir = 0.0025f + 0.9975f * norm * norm;
            }
            const float g_coeff = (target_vir > impl_->vir_gate_gain) ? vir_open_coeff : vir_close_coeff;
            impl_->vir_gate_gain += (target_vir - impl_->vir_gate_gain) * g_coeff;
            voc_gate = impl_->vir_gate_gain;
        } else {
            impl_->vir_gate_gain += (1.0f - impl_->vir_gate_gain) * vir_open_coeff;
            voc_gate = impl_->vir_gate_gain;
        }

        const float mixed_l = (voc_l * voc_gate) * impl_->smooth_vocal_gain + bg_l * impl_->smooth_inst_gain;
        const float mixed_r = (voc_r * voc_gate) * impl_->smooth_vocal_gain + bg_r * impl_->smooth_inst_gain;

        if (impl_->enabled_blend < target_enable) {
            impl_->enabled_blend = std::min(target_enable, impl_->enabled_blend + enable_step);
        } else if (impl_->enabled_blend > target_enable) {
            impl_->enabled_blend = std::max(target_enable, impl_->enabled_blend - enable_step);
        }

        if (impl_->silence_gate < 1.0f) {
            impl_->silence_gate = std::min(1.0f, impl_->silence_gate + gate_step);
        }

        float final_l = mixed_l;
        float final_r = mixed_r;
        if (impl_->enabled_blend < 1.0f) {
            const float ew = 0.5f * (1.0f - std::cos(kPiF * impl_->enabled_blend));
            final_l = (1.0f - ew) * dry_l + ew * mixed_l;
            final_r = (1.0f - ew) * dry_r + ew * mixed_r;
        }

        interleaved_lr[2u * i] = soft_safety_limit(final_l * impl_->silence_gate);
        interleaved_lr[2u * i + 1u] = soft_safety_limit(final_r * impl_->silence_gate);
    }

    if (block_had_underrun) {
        impl_->underrun_count.fetch_add(1u, std::memory_order_relaxed);
    }

    impl_->neural_active_flag.store(
        want_neural && impl_->neural_blend > 0.01f,
        std::memory_order_release);

    // Apply zero-tempo-drift karaoke key transposition after stem remixing.
    impl_->pitch_shifter.process_stereo_f32(
        interleaved_lr,
        frames,
        safe_rate,
        params.pitch_semitones);
}

NeuralSingTelemetry NeuralSingStream::telemetry() const {
    NeuralSingTelemetry t{};
    if (!impl_) {
        return t;
    }

    t.neural_active = impl_->neural_active_flag.load(std::memory_order_acquire);
    t.last_inference_ms = impl_->last_inference_ms.load(std::memory_order_relaxed);
    t.windows_processed = impl_->windows_processed.load(std::memory_order_acquire);
    t.underrun_count = impl_->underrun_count.load(std::memory_order_relaxed);

    {
        std::lock_guard<std::mutex> lock(impl_->control_mutex);
        t.model_loaded = (impl_->active_model != nullptr);
        t.gpu_directml = impl_->cached_is_gpu;
        t.provider_name = impl_->cached_provider;
        t.model_name = impl_->cached_model_name;
    }

    if (t.neural_active) {
        t.status_text = "Neural stems active (" + t.provider_name + ")";
    } else if (t.model_loaded && impl_->neural_requested.load(std::memory_order_acquire)) {
        t.status_text = "Priming neural stems (instant preview active)";
    } else if (t.model_loaded) {
        t.status_text = "Model ready (" + t.provider_name + ")";
    } else {
        t.status_text = "Instant DSP vocal separator";
    }

    return t;
}

bool NeuralSingStream::wait_for_windows(
    std::uint64_t target_windows,
    std::uint32_t timeout_ms) const {
    if (!impl_) {
        return false;
    }
    std::unique_lock<std::mutex> lock(impl_->wait_mutex);
    return impl_->wait_cv.wait_for(
        lock,
        std::chrono::milliseconds(timeout_ms),
        [&]() {
            return impl_->windows_processed.load(std::memory_order_acquire) >= target_windows;
        });
}

} // namespace betteram::core
