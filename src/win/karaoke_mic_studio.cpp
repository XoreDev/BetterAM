#include "karaoke_mic_studio.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <combaseapi.h>
#include <mmreg.h>
#include <mmdeviceapi.h>
#include <propsys.h>
#include <Audioclient.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <limits>
#include <mutex>
#include <numbers>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace betteram::win {

namespace {

// Local copies of standard GUIDs/PROPERTYKEYs to avoid <initguid.h> LNK2005 collisions in betteram_win.
constexpr PROPERTYKEY kPkeyDeviceFriendlyName = {
    {0xa45c254eU, 0xdf1cU, 0x4efdU, {0x80U, 0x20U, 0x67U, 0xd1U, 0x46U, 0xa8U, 0x50U, 0xe0U}},
    14U
};

constexpr GUID kSubtypeIeeeFloat = {
    0x00000003U, 0x0000U, 0x0010U, {0x80U, 0x00U, 0x00U, 0xaaU, 0x00U, 0x38U, 0x9bU, 0x71U}
};

constexpr GUID kSubtypePcm = {
    0x00000001U, 0x0000U, 0x0010U, {0x80U, 0x00U, 0x00U, 0xaaU, 0x00U, 0x38U, 0x9bU, 0x71U}
};

constexpr std::uint32_t kMinSampleRateHz = 8000U;
constexpr std::uint32_t kMaxSampleRateHz = 192000U;
constexpr std::uint32_t kRefSampleRateHz = 44100U;

// Base Freeverb / Schroeder hall delay lengths at 44.1 kHz
constexpr std::array<std::size_t, 4> kCombTunings44k = {1116U, 1277U, 1422U, 1617U};
constexpr std::array<std::size_t, 2> kAllpassTunings44k = {556U, 441U};
constexpr std::size_t kStereoSpread44k = 23U;
constexpr float kReverbFeedback = 0.82f;
constexpr float kReverbDamp = 0.35f;
constexpr float kEchoDelaySec = 0.160f;
constexpr float kEchoFeedback = 0.28f;

[[nodiscard]] std::size_t scale_delay_samples(std::size_t base_at_44k, std::uint32_t sample_rate_hz) noexcept {
    const double scaled = static_cast<double>(base_at_44k) *
                          (static_cast<double>(sample_rate_hz) / static_cast<double>(kRefSampleRateHz));
    return std::max<std::size_t>(1U, static_cast<std::size_t>(std::llround(scaled)));
}

[[nodiscard]] std::size_t max_delay_capacity(std::size_t base_at_44k) noexcept {
    return scale_delay_samples(base_at_44k, kMaxSampleRateHz) + 8U;
}

[[nodiscard]] float sanitize_sample(float x) noexcept {
    if (!std::isfinite(x)) {
        return 0.0f;
    }
    if (x > -1e-24f && x < 1e-24f) {
        return 0.0f;
    }
    return x;
}

[[nodiscard]] KaraokeMicConfig sanitize_mic_config(KaraokeMicConfig cfg) noexcept {
    if (!std::isfinite(cfg.mic_gain)) {
        cfg.mic_gain = 1.0f;
    }
    cfg.mic_gain = std::clamp(cfg.mic_gain, 0.0f, 2.0f);

    if (!std::isfinite(cfg.reverb_wet)) {
        cfg.reverb_wet = 0.35f;
    }
    cfg.reverb_wet = std::clamp(cfg.reverb_wet, 0.0f, 1.0f);

    if (!std::isfinite(cfg.echo_wet)) {
        cfg.echo_wet = 0.15f;
    }
    cfg.echo_wet = std::clamp(cfg.echo_wet, 0.0f, 0.6f);

    if (!std::isfinite(cfg.gate_threshold_db)) {
        cfg.gate_threshold_db = -44.0f;
    }
    cfg.gate_threshold_db = std::clamp(cfg.gate_threshold_db, -90.0f, 0.0f);
    return cfg;
}

// Smooth C1-continuous soft-clip safety limiter strictly bounded below -1.0 dBFS (~0.89125).
[[nodiscard]] float soft_limit_minus1dbfs(float x) noexcept {
    constexpr float kLimit = 0.89125094f; // 10^(-1 / 20)
    constexpr float kKnee = 0.70794578f;  // 10^(-3 / 20)
    constexpr float kHeadroom = kLimit - kKnee;

    if (!std::isfinite(x)) {
        return 0.0f;
    }
    const float ax = std::abs(x);
    if (ax <= kKnee) {
        return x;
    }
    const float excess = (ax - kKnee) / kHeadroom;
    const float shaped = kKnee + kHeadroom * std::tanh(excess);
    return (x >= 0.0f) ? shaped : -shaped;
}

[[nodiscard]] float exp_time_coeff(float time_sec, std::uint32_t sample_rate_hz) noexcept {
    if (time_sec <= 0.0f || sample_rate_hz == 0U) {
        return 0.0f;
    }
    return std::exp(-1.0f / (time_sec * static_cast<float>(sample_rate_hz)));
}

[[nodiscard]] std::string wide_to_utf8(const wchar_t* w) {
    if (!w || !*w) {
        return {};
    }
    const std::size_t wlen_sz = std::wcslen(w);
    if (wlen_sz == 0U || wlen_sz > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        return {};
    }
    const int wlen = static_cast<int>(wlen_sz);
    const int needed = WideCharToMultiByte(CP_UTF8, 0, w, wlen, nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(needed), '\0');
    const int written = WideCharToMultiByte(CP_UTF8, 0, w, wlen, out.data(), needed, nullptr, nullptr);
    if (written <= 0) {
        return {};
    }
    out.resize(static_cast<std::size_t>(written));
    return out;
}

[[nodiscard]] HRESULT create_mm_device_enumerator(IMMDeviceEnumerator** out_enumerator) noexcept {
    if (!out_enumerator) {
        return E_POINTER;
    }
    *out_enumerator = nullptr;
    HRESULT hr = CoCreateInstance(
        __uuidof(MMDeviceEnumerator),
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(out_enumerator));
    if (SUCCEEDED(hr) && *out_enumerator) {
        return hr;
    }
    return CoCreateInstance(
        __uuidof(MMDeviceEnumerator),
        nullptr,
        CLSCTX_ALL,
        IID_PPV_ARGS(out_enumerator));
}

[[nodiscard]] std::string query_device_friendly_name(IMMDevice* device) {
    if (!device) {
        return {};
    }
    std::string name;
    IPropertyStore* props = nullptr;
    if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &props)) && props) {
        PROPVARIANT pv;
        PropVariantInit(&pv);
        if (SUCCEEDED(props->GetValue(kPkeyDeviceFriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
            name = wide_to_utf8(pv.pwszVal);
        }
        PropVariantClear(&pv);
        props->Release();
    }
    return name;
}

enum class CaptureSampleFormat {
    Unknown,
    Float32,
    Int16,
    Int24,
    Int32,
};

[[nodiscard]] CaptureSampleFormat identify_capture_format(const WAVEFORMATEX* wfx) noexcept {
    if (!wfx || wfx->nChannels == 0U || wfx->nSamplesPerSec == 0U) {
        return CaptureSampleFormat::Unknown;
    }

    if (wfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && wfx->wBitsPerSample == 32U) {
        return CaptureSampleFormat::Float32;
    }
    if (wfx->wFormatTag == WAVE_FORMAT_PCM) {
        if (wfx->wBitsPerSample == 16U) {
            return CaptureSampleFormat::Int16;
        }
        if (wfx->wBitsPerSample == 24U) {
            return CaptureSampleFormat::Int24;
        }
        if (wfx->wBitsPerSample == 32U) {
            return CaptureSampleFormat::Int32;
        }
        return CaptureSampleFormat::Unknown;
    }
    if (wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
        wfx->cbSize >= (sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wfx);
        if (std::memcmp(&ext->SubFormat, &kSubtypeIeeeFloat, sizeof(GUID)) == 0 && wfx->wBitsPerSample == 32U) {
            return CaptureSampleFormat::Float32;
        }
        if (std::memcmp(&ext->SubFormat, &kSubtypePcm, sizeof(GUID)) == 0) {
            if (wfx->wBitsPerSample == 16U) {
                return CaptureSampleFormat::Int16;
            }
            if (wfx->wBitsPerSample == 24U) {
                return CaptureSampleFormat::Int24;
            }
            if (wfx->wBitsPerSample == 32U) {
                return CaptureSampleFormat::Int32;
            }
        }
    }
    return CaptureSampleFormat::Unknown;
}

void decode_capture_packet_to_mono(
    const BYTE* data,
    UINT32 num_frames,
    DWORD flags,
    CaptureSampleFormat fmt,
    std::uint32_t channels,
    std::vector<float>& out_mono) {
    out_mono.resize(static_cast<std::size_t>(num_frames));
    if (num_frames == 0U) {
        return;
    }
    if (!data || (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0U || channels == 0U) {
        std::fill(out_mono.begin(), out_mono.end(), 0.0f);
        return;
    }

    const float inv_ch = 1.0f / static_cast<float>(channels);
    const std::size_t ch_count = static_cast<std::size_t>(channels);

    switch (fmt) {
        case CaptureSampleFormat::Float32: {
            const auto* src = reinterpret_cast<const float*>(data);
            for (std::size_t f = 0; f < static_cast<std::size_t>(num_frames); ++f) {
                float sum = 0.0f;
                const std::size_t base = f * ch_count;
                for (std::size_t c = 0; c < ch_count; ++c) {
                    sum += sanitize_sample(src[base + c]);
                }
                out_mono[f] = std::clamp(sum * inv_ch, -4.0f, 4.0f);
            }
            break;
        }
        case CaptureSampleFormat::Int16: {
            constexpr float kScale16 = 1.0f / 32768.0f;
            const auto* src = reinterpret_cast<const std::int16_t*>(data);
            for (std::size_t f = 0; f < static_cast<std::size_t>(num_frames); ++f) {
                float sum = 0.0f;
                const std::size_t base = f * ch_count;
                for (std::size_t c = 0; c < ch_count; ++c) {
                    sum += static_cast<float>(src[base + c]) * kScale16;
                }
                out_mono[f] = sum * inv_ch;
            }
            break;
        }
        case CaptureSampleFormat::Int24: {
            constexpr float kScale24 = 1.0f / 8388608.0f;
            for (std::size_t f = 0; f < static_cast<std::size_t>(num_frames); ++f) {
                float sum = 0.0f;
                const std::size_t base = f * ch_count * 3U;
                for (std::size_t c = 0; c < ch_count; ++c) {
                    const std::size_t off = base + c * 3U;
                    std::int32_t v = static_cast<std::int32_t>(data[off]) |
                                     (static_cast<std::int32_t>(data[off + 1U]) << 8) |
                                     (static_cast<std::int32_t>(data[off + 2U]) << 16);
                    if ((v & 0x00800000) != 0) {
                        v |= static_cast<std::int32_t>(0xFF000000U);
                    }
                    sum += static_cast<float>(v) * kScale24;
                }
                out_mono[f] = sum * inv_ch;
            }
            break;
        }
        case CaptureSampleFormat::Int32: {
            constexpr float kScale32 = 1.0f / 2147483648.0f;
            const auto* src = reinterpret_cast<const std::int32_t*>(data);
            for (std::size_t f = 0; f < static_cast<std::size_t>(num_frames); ++f) {
                float sum = 0.0f;
                const std::size_t base = f * ch_count;
                for (std::size_t c = 0; c < ch_count; ++c) {
                    sum += static_cast<float>(src[base + c]) * kScale32;
                }
                out_mono[f] = sum * inv_ch;
            }
            break;
        }
        case CaptureSampleFormat::Unknown:
        default:
            std::fill(out_mono.begin(), out_mono.end(), 0.0f);
            break;
    }
}

// Lock-free single-producer single-consumer mono audio ring buffer.
class MonoSpscRingBuffer {
public:
    static constexpr std::size_t kCapacity = 16384U; // Power of 2 (~341 ms @ 48 kHz)
    static constexpr std::size_t kMask = kCapacity - 1U;

    // Producer-only
    void push(const float* src, std::size_t count) noexcept {
        if (!src || count == 0U) {
            return;
        }
        const std::size_t w = write_pos_.load(std::memory_order_relaxed);
        const std::size_t r = read_pos_.load(std::memory_order_acquire);
        const std::size_t used = w - r;
        const std::size_t free_space = (used < kCapacity) ? (kCapacity - used) : 0U;
        if (free_space == 0U) {
            return;
        }

        // If incoming packet exceeds free space, keep its newest tail.
        std::size_t src_offset = 0U;
        std::size_t to_write = count;
        if (to_write > free_space) {
            src_offset = to_write - free_space;
            to_write = free_space;
        }

        for (std::size_t i = 0; i < to_write; ++i) {
            buffer_[(w + i) & kMask] = src[src_offset + i];
        }
        write_pos_.store(w + to_write, std::memory_order_release);
    }

    // Consumer-only: drops oldest samples if latency exceeds max_latency.
    [[nodiscard]] std::size_t pop(
        float* dst,
        std::size_t count,
        std::size_t max_latency,
        std::size_t target_latency) noexcept {
        if (!dst || count == 0U) {
            return 0U;
        }
        std::size_t r = read_pos_.load(std::memory_order_relaxed);
        const std::size_t w = write_pos_.load(std::memory_order_acquire);
        std::size_t avail = w - r;

        if (max_latency > target_latency && avail > max_latency) {
            r = w - target_latency;
            avail = target_latency;
        }

        const std::size_t to_read = std::min(avail, count);
        for (std::size_t i = 0; i < to_read; ++i) {
            dst[i] = buffer_[(r + i) & kMask];
        }
        read_pos_.store(r + to_read, std::memory_order_release);
        return to_read;
    }

    // Consumer-only: discards all buffered samples.
    void discard_all_consumer() noexcept {
        const std::size_t w = write_pos_.load(std::memory_order_acquire);
        read_pos_.store(w, std::memory_order_release);
    }

private:
    std::array<float, kCapacity> buffer_{};
    std::atomic<std::size_t> write_pos_{0U};
    std::uint8_t cacheline_pad_[64]{};
    std::atomic<std::size_t> read_pos_{0U};
};

} // namespace

// ============================================================================
// Pure Pitch & Note Mapping Helpers
// ============================================================================

std::string hz_to_note_name(float hz, float* cents_out) {
    if (!std::isfinite(hz) || hz <= 0.0f) {
        if (cents_out) {
            *cents_out = 0.0f;
        }
        return "--";
    }

    static constexpr std::array<const char*, 12> kNoteNames = {
        "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"
    };

    const double midi_f = 69.0 + 12.0 * std::log2(static_cast<double>(hz) / 440.0);
    const long long midi_ll = std::llround(midi_f);
    const int midi_round = static_cast<int>(std::clamp(midi_ll, -12LL, 144LL));
    float cents = static_cast<float>((midi_f - static_cast<double>(midi_round)) * 100.0);
    cents = std::clamp(cents, -50.0f, 50.0f);
    if (std::abs(cents) < 1e-4f) {
        cents = 0.0f;
    }
    if (cents_out) {
        *cents_out = cents;
    }

    int note_index = midi_round % 12;
    if (note_index < 0) {
        note_index += 12;
    }
    const int octave = (midi_round - note_index) / 12 - 1;
    return std::string(kNoteNames[static_cast<std::size_t>(note_index)]) + std::to_string(octave);
}

std::uint32_t pack_note_name_u32(std::string_view note) noexcept {
    if (note.empty()) {
        return 0x00002D2DU; // "--"
    }
    std::uint32_t packed = 0U;
    const std::size_t n = std::min<std::size_t>(note.size(), 4U);
    for (std::size_t i = 0; i < n; ++i) {
        packed |= static_cast<std::uint32_t>(static_cast<unsigned char>(note[i])) << (i * 8U);
    }
    return packed;
}

VocalPitchReading detect_vocal_pitch_yin(
    const float* mono_samples,
    std::size_t count,
    std::uint32_t sample_rate_hz) {
    VocalPitchReading reading{};
    reading.note_name = "--";
    reading.mic_level_db = -96.0f;
    reading.active = false;

    if (!mono_samples || count < 64U || sample_rate_hz < kMinSampleRateHz || sample_rate_hz > 384000U) {
        return reading;
    }

    // Cap analysis to the most recent ~55 ms (at least 2048 samples when available) for low latency and speed.
    const std::size_t ideal_window = std::clamp<std::size_t>(
        static_cast<std::size_t>(sample_rate_hz / 18U),
        1024U,
        8192U);
    const std::size_t win_len = std::min(count, std::max<std::size_t>(ideal_window, 2048U));
    const float* x = mono_samples + (count - win_len);

    // Compute DC-removed RMS level.
    double mean = 0.0;
    for (std::size_t i = 0; i < win_len; ++i) {
        const float s = std::isfinite(x[i]) ? x[i] : 0.0f;
        mean += static_cast<double>(s);
    }
    mean /= static_cast<double>(win_len);

    double energy = 0.0;
    for (std::size_t i = 0; i < win_len; ++i) {
        const double v = (std::isfinite(x[i]) ? static_cast<double>(x[i]) : 0.0) - mean;
        energy += v * v;
    }
    const double rms = std::sqrt(energy / static_cast<double>(win_len));
    if (rms > 1e-10) {
        reading.mic_level_db = static_cast<float>(std::clamp(20.0 * std::log10(rms), -96.0, 0.0));
    } else {
        reading.mic_level_db = -96.0f;
    }

    // Reject silence / noise floor below -54 dBFS.
    if (reading.mic_level_db < -54.0f) {
        return reading;
    }

    constexpr double kMinVocalHz = 75.0;
    constexpr double kMaxVocalHz = 1100.0;

    const std::size_t tau_min = std::max<std::size_t>(
        2U,
        static_cast<std::size_t>(std::floor(static_cast<double>(sample_rate_hz) / kMaxVocalHz)));
    const std::size_t desired_tau_max =
        static_cast<std::size_t>(std::ceil(static_cast<double>(sample_rate_hz) / kMinVocalHz)) + 1U;
    const std::size_t max_possible_tau = (win_len / 2U > 1U) ? (win_len / 2U - 1U) : 0U;
    const std::size_t tau_max = std::min(desired_tau_max, max_possible_tau);

    if (tau_max <= tau_min + 2U) {
        return reading;
    }

    const std::size_t integration_len = win_len - tau_max;
    std::vector<double> diff_fn(tau_max + 1U, 0.0);
    std::vector<double> cmndf(tau_max + 1U, 1.0);

    // Step 2 & 3: Difference function d(tau) and cumulative mean normalized difference d'(tau).
    double running_sum = 0.0;
    for (std::size_t tau = 1U; tau <= tau_max; ++tau) {
        double sum = 0.0;
        for (std::size_t j = 0; j < integration_len; ++j) {
            const double a = std::isfinite(x[j]) ? static_cast<double>(x[j]) : 0.0;
            const double b = std::isfinite(x[j + tau]) ? static_cast<double>(x[j + tau]) : 0.0;
            const double d = a - b;
            sum += d * d;
        }
        diff_fn[tau] = sum;
        running_sum += sum;
        if (running_sum > 1e-18) {
            cmndf[tau] = sum * static_cast<double>(tau) / running_sum;
        } else {
            cmndf[tau] = 1.0;
        }
    }

    // Step 4: Absolute threshold search (prevents octave errors on rich harmonic vocals).
    constexpr double kPrimaryThreshold = 0.15;
    constexpr double kFallbackThreshold = 0.28;
    std::size_t best_tau = 0U;

    for (std::size_t tau = tau_min; tau <= tau_max; ++tau) {
        if (cmndf[tau] < kPrimaryThreshold) {
            while (tau + 1U <= tau_max && cmndf[tau + 1U] < cmndf[tau]) {
                ++tau;
            }
            best_tau = tau;
            break;
        }
    }

    if (best_tau == 0U) {
        double min_val = 1.0;
        for (std::size_t tau = tau_min; tau <= tau_max; ++tau) {
            if (cmndf[tau] < min_val) {
                min_val = cmndf[tau];
                best_tau = tau;
            }
        }
        if (best_tau == 0U || min_val > kFallbackThreshold) {
            return reading;
        }
    }

    // Step 5: Parabolic interpolation on the difference function d(tau) around best_tau.
    double refined_tau = static_cast<double>(best_tau);
    if (best_tau > 1U && best_tau < tau_max) {
        const double d0 = diff_fn[best_tau - 1U];
        const double d1 = diff_fn[best_tau];
        const double d2 = diff_fn[best_tau + 1U];
        const double curv = d0 - 2.0 * d1 + d2;
        if (curv > 1e-18 && d0 >= d1 && d2 >= d1) {
            const double delta = std::clamp((d0 - d2) / (2.0 * curv), -0.5, 0.5);
            refined_tau += delta;
        } else {
            const double c0 = cmndf[best_tau - 1U];
            const double c1 = cmndf[best_tau];
            const double c2 = cmndf[best_tau + 1U];
            const double c_curv = c0 - 2.0 * c1 + c2;
            if (c_curv > 1e-18) {
                const double delta = std::clamp((c0 - c2) / (2.0 * c_curv), -0.5, 0.5);
                refined_tau += delta;
            }
        }
    }

    if (refined_tau <= 0.0) {
        return reading;
    }

    const double freq_hz = static_cast<double>(sample_rate_hz) / refined_tau;
    if (!std::isfinite(freq_hz) || freq_hz < 70.0 || freq_hz > 1150.0) {
        return reading;
    }

    reading.frequency_hz = static_cast<float>(freq_hz);
    reading.confidence = static_cast<float>(std::clamp(1.0 - cmndf[best_tau], 0.0, 1.0));
    reading.note_name = hz_to_note_name(reading.frequency_hz, &reading.cents_offset);
    reading.active = true;
    return reading;
}

// ============================================================================
// KaraokeVocalChain
// ============================================================================

void KaraokeVocalChain::CombFilter::clear() noexcept {
    std::fill(buffer.begin(), buffer.end(), 0.0f);
    index = 0U;
    filter_store = 0.0f;
}

float KaraokeVocalChain::CombFilter::process(float input, float feedback, float damp) noexcept {
    const float out = buffer[index];
    filter_store = out * (1.0f - damp) + filter_store * damp;
    if (filter_store > -1e-24f && filter_store < 1e-24f) {
        filter_store = 0.0f;
    }
    buffer[index] = input + filter_store * feedback;
    ++index;
    if (index >= length) {
        index = 0U;
    }
    return out;
}

void KaraokeVocalChain::AllpassFilter::clear() noexcept {
    std::fill(buffer.begin(), buffer.end(), 0.0f);
    index = 0U;
}

float KaraokeVocalChain::AllpassFilter::process(float input) noexcept {
    const float buf_out = buffer[index];
    const float out = -input + buf_out;
    float next_val = input + buf_out * 0.5f;
    if (next_val > -1e-24f && next_val < 1e-24f) {
        next_val = 0.0f;
    }
    buffer[index] = next_val;
    ++index;
    if (index >= length) {
        index = 0U;
    }
    return out;
}

KaraokeVocalChain::KaraokeVocalChain() {
    // Pre-allocate all delay buffers up to 192 kHz so prepare() and process_mono_to_stereo()
    // are 100% allocation-free on audio threads.
    for (std::size_t i = 0; i < kNumCombs; ++i) {
        combs_l_[i].buffer.assign(max_delay_capacity(kCombTunings44k[i]), 0.0f);
        combs_r_[i].buffer.assign(max_delay_capacity(kCombTunings44k[i] + kStereoSpread44k), 0.0f);
    }
    for (std::size_t i = 0; i < kNumAllpasses; ++i) {
        allpasses_l_[i].buffer.assign(max_delay_capacity(kAllpassTunings44k[i]), 0.0f);
        allpasses_r_[i].buffer.assign(max_delay_capacity(kAllpassTunings44k[i] + kStereoSpread44k), 0.0f);
    }

    const std::size_t max_echo_samples =
        static_cast<std::size_t>(std::ceil(static_cast<double>(kEchoDelaySec) *
                                           static_cast<double>(kMaxSampleRateHz))) + 8U;
    echo_buf_l_.assign(max_echo_samples, 0.0f);
    echo_buf_r_.assign(max_echo_samples, 0.0f);

    prepare(48000U);
}

void KaraokeVocalChain::prepare(std::uint32_t sample_rate_hz) noexcept {
    const std::uint32_t fs = std::clamp(sample_rate_hz, kMinSampleRateHz, kMaxSampleRateHz);
    sample_rate_hz_ = fs;
    const double fs_d = static_cast<double>(fs);

    // 1. 85 Hz 2nd-order Butterworth HPF (Q = 1 / sqrt(2))
    {
        constexpr double kHpfFreqHz = 85.0;
        constexpr double kButterworthQ = 0.7071067811865475244;
        const double w0 = 2.0 * std::numbers::pi_v<double> * kHpfFreqHz / fs_d;
        const double cos_w0 = std::cos(w0);
        const double sin_w0 = std::sin(w0);
        const double alpha = sin_w0 / (2.0 * kButterworthQ);
        const double a0 = 1.0 + alpha;
        hpf_.b0 = static_cast<float>(((1.0 + cos_w0) * 0.5) / a0);
        hpf_.b1 = static_cast<float>((-(1.0 + cos_w0)) / a0);
        hpf_.b2 = static_cast<float>(((1.0 + cos_w0) * 0.5) / a0);
        hpf_.a1 = static_cast<float>((-2.0 * cos_w0) / a0);
        hpf_.a2 = static_cast<float>((1.0 - alpha) / a0);
    }

    // 2. +2.5 dB @ 3.5 kHz warm vocal presence peaking EQ (Q = 1.1)
    {
        constexpr double kPresenceHz = 3500.0;
        if (fs_d > kPresenceHz * 2.2) {
            constexpr double kGainDb = 2.5;
            constexpr double kPresenceQ = 1.1;
            const double amp = std::pow(10.0, kGainDb / 40.0);
            const double w0 = 2.0 * std::numbers::pi_v<double> * kPresenceHz / fs_d;
            const double cos_w0 = std::cos(w0);
            const double sin_w0 = std::sin(w0);
            const double alpha = sin_w0 / (2.0 * kPresenceQ);
            const double a0 = 1.0 + alpha / amp;
            presence_eq_.b0 = static_cast<float>((1.0 + alpha * amp) / a0);
            presence_eq_.b1 = static_cast<float>((-2.0 * cos_w0) / a0);
            presence_eq_.b2 = static_cast<float>((1.0 - alpha * amp) / a0);
            presence_eq_.a1 = static_cast<float>((-2.0 * cos_w0) / a0);
            presence_eq_.a2 = static_cast<float>((1.0 - alpha / amp) / a0);
            presence_eq_active_ = true;
        } else {
            presence_eq_.b0 = 1.0f;
            presence_eq_.b1 = 0.0f;
            presence_eq_.b2 = 0.0f;
            presence_eq_.a1 = 0.0f;
            presence_eq_.a2 = 0.0f;
            presence_eq_active_ = false;
        }
    }

    // 3. Noise gate envelope & gain smoothing coefficients
    gate_env_rel_coeff_ = exp_time_coeff(0.015f, fs);
    gate_gain_att_coeff_ = exp_time_coeff(0.00012f, fs); // fast vocal transient open without clicks
    gate_gain_rel_coeff_ = exp_time_coeff(0.030f, fs);
    gate_hold_samples_ = std::max<std::uint32_t>(1U, static_cast<std::uint32_t>(std::llround(0.025 * fs_d)));

    // 4. 3:1 soft-knee compressor detector coefficients
    comp_att_coeff_ = exp_time_coeff(0.005f, fs);
    comp_rel_coeff_ = exp_time_coeff(0.080f, fs);

    // 5. Stereo Freeverb / Schroeder hall delay lengths (clamped to pre-allocated capacity)
    for (std::size_t i = 0; i < kNumCombs; ++i) {
        combs_l_[i].length = std::min(
            scale_delay_samples(kCombTunings44k[i], fs),
            combs_l_[i].buffer.size());
        combs_r_[i].length = std::min(
            scale_delay_samples(kCombTunings44k[i] + kStereoSpread44k, fs),
            combs_r_[i].buffer.size());
    }
    for (std::size_t i = 0; i < kNumAllpasses; ++i) {
        allpasses_l_[i].length = std::min(
            scale_delay_samples(kAllpassTunings44k[i], fs),
            allpasses_l_[i].buffer.size());
        allpasses_r_[i].length = std::min(
            scale_delay_samples(kAllpassTunings44k[i] + kStereoSpread44k, fs),
            allpasses_r_[i].buffer.size());
    }

    // 6. 160 ms stereo ping-pong slapback echo delay + ~4.5 kHz warm feedback LP
    const std::size_t desired_echo =
        std::max<std::size_t>(1U, static_cast<std::size_t>(std::llround(static_cast<double>(kEchoDelaySec) * fs_d)));
    echo_length_ = std::min(desired_echo, std::min(echo_buf_l_.size(), echo_buf_r_.size()));
    const double lp_w = 2.0 * std::numbers::pi_v<double> * 4500.0 / fs_d;
    echo_lp_coeff_ = static_cast<float>(std::clamp(1.0 - std::exp(-lp_w), 0.05, 0.95));

    reset();
}

void KaraokeVocalChain::reset() noexcept {
    hpf_.reset();
    presence_eq_.reset();
    gate_env_ = 0.0f;
    gate_gain_ = 0.0f;
    gate_hold_counter_ = 0U;
    gate_open_ = false;
    comp_env_ = 0.0f;

    for (auto& c : combs_l_) {
        c.clear();
    }
    for (auto& c : combs_r_) {
        c.clear();
    }
    for (auto& ap : allpasses_l_) {
        ap.clear();
    }
    for (auto& ap : allpasses_r_) {
        ap.clear();
    }

    std::fill(echo_buf_l_.begin(), echo_buf_l_.end(), 0.0f);
    std::fill(echo_buf_r_.begin(), echo_buf_r_.end(), 0.0f);
    echo_index_ = 0U;
    echo_lp_l_ = 0.0f;
    echo_lp_r_ = 0.0f;
}

void KaraokeVocalChain::process_mono_to_stereo(
    const float* mono_in,
    float* stereo_out,
    std::size_t frames,
    const KaraokeMicConfig& raw_cfg) noexcept {
    if (!mono_in || !stereo_out || frames == 0U) {
        return;
    }

    const KaraokeMicConfig cfg = sanitize_mic_config(raw_cfg);
    const float open_thresh = std::pow(10.0f, cfg.gate_threshold_db / 20.0f);
    const float close_thresh = std::pow(10.0f, (cfg.gate_threshold_db - 4.0f) / 20.0f);

    // 3:1 soft-knee compressor constants
    constexpr float kCompThresholdDb = -18.0f;
    constexpr float kCompInvRatioMinusOne = (1.0f / 3.0f) - 1.0f; // -2/3
    constexpr float kCompKneeDb = 6.0f;
    constexpr float kCompHalfKneeDb = kCompKneeDb * 0.5f;
    constexpr float kCompMakeupDb = 2.5f;

    const float rev_wet_gain = 0.65f * cfg.reverb_wet;
    const float echo_wet_gain = 0.55f * cfg.echo_wet;

    for (std::size_t i = 0; i < frames; ++i) {
        // Stage 1: 85 Hz 2nd-order Butterworth HPF
        float s = hpf_.process(sanitize_sample(mono_in[i]));

        // Stage 2: Smooth attack/release noise gate with 4 dB hysteresis + 25 ms hold
        const float abs_s = std::abs(s);
        if (abs_s > gate_env_) {
            gate_env_ = abs_s;
        } else {
            gate_env_ = gate_env_rel_coeff_ * gate_env_ + (1.0f - gate_env_rel_coeff_) * abs_s;
        }
        if (gate_env_ < 1e-24f) {
            gate_env_ = 0.0f;
        }

        if (gate_env_ >= open_thresh) {
            gate_open_ = true;
            gate_hold_counter_ = gate_hold_samples_;
        } else if (gate_open_) {
            if (gate_hold_counter_ > 0U) {
                --gate_hold_counter_;
            } else if (gate_env_ < close_thresh) {
                gate_open_ = false;
            }
        }

        const float target_gate = gate_open_ ? 1.0f : 0.0f;
        const float gate_coeff = (target_gate > gate_gain_) ? gate_gain_att_coeff_ : gate_gain_rel_coeff_;
        gate_gain_ = gate_coeff * gate_gain_ + (1.0f - gate_coeff) * target_gate;
        if (gate_gain_ < 1e-7f) {
            gate_gain_ = 0.0f;
        }
        s *= gate_gain_;

        // Stage 3: 3:1 soft-knee vocal compressor + warm +2.5 dB @ 3.5 kHz presence lift
        if (cfg.monitor_compression) {
            const float level = std::abs(s);
            const float c_coeff = (level > comp_env_) ? comp_att_coeff_ : comp_rel_coeff_;
            comp_env_ = c_coeff * comp_env_ + (1.0f - c_coeff) * level;
            if (comp_env_ < 1e-24f) {
                comp_env_ = 0.0f;
            }

            const float env_db = (comp_env_ > 1e-7f) ? (20.0f * std::log10(comp_env_)) : -140.0f;
            const float overshoot = env_db - kCompThresholdDb;
            float gr_db = 0.0f;
            if (overshoot > -kCompHalfKneeDb) {
                if (overshoot < kCompHalfKneeDb) {
                    const float x = overshoot + kCompHalfKneeDb;
                    gr_db = kCompInvRatioMinusOne * (x * x) / (2.0f * kCompKneeDb);
                } else {
                    gr_db = kCompInvRatioMinusOne * overshoot;
                }
            }
            const float comp_gain = std::pow(10.0f, (gr_db + kCompMakeupDb) / 20.0f);
            s *= comp_gain;

            if (presence_eq_active_) {
                s = presence_eq_.process(s);
            }
        }

        const float dry = s * cfg.mic_gain;

        // Stage 4: Stereo 4-comb + 2-allpass Freeverb/Schroeder Karaoke Hall Reverb
        float rev_l = 0.0f;
        float rev_r = 0.0f;
        const float rev_in = dry * 0.25f;
        for (std::size_t c = 0; c < kNumCombs; ++c) {
            rev_l += combs_l_[c].process(rev_in, kReverbFeedback, kReverbDamp);
            rev_r += combs_r_[c].process(rev_in, kReverbFeedback, kReverbDamp);
        }
        for (std::size_t a = 0; a < kNumAllpasses; ++a) {
            rev_l = allpasses_l_[a].process(rev_l);
            rev_r = allpasses_r_[a].process(rev_r);
        }

        // Stage 5: Stereo 160 ms ping-pong vocal slapback echo
        const float echo_l_out = echo_buf_l_[echo_index_];
        const float echo_r_out = echo_buf_r_[echo_index_];
        echo_lp_l_ += echo_lp_coeff_ * (echo_l_out - echo_lp_l_);
        echo_lp_r_ += echo_lp_coeff_ * (echo_r_out - echo_lp_r_);
        if (echo_lp_l_ > -1e-24f && echo_lp_l_ < 1e-24f) {
            echo_lp_l_ = 0.0f;
        }
        if (echo_lp_r_ > -1e-24f && echo_lp_r_ < 1e-24f) {
            echo_lp_r_ = 0.0f;
        }
        echo_buf_l_[echo_index_] = dry + echo_lp_r_ * kEchoFeedback;
        echo_buf_r_[echo_index_] = echo_lp_l_ * (kEchoFeedback + 0.08f);
        ++echo_index_;
        if (echo_index_ >= echo_length_) {
            echo_index_ = 0U;
        }

        // Stage 6: Wet/dry mix + -1.0 dBFS soft-clip safety limiter
        const float mixed_l = dry + rev_l * rev_wet_gain + echo_l_out * echo_wet_gain;
        const float mixed_r = dry + rev_r * rev_wet_gain + echo_r_out * echo_wet_gain;
        stereo_out[i * 2U + 0U] = soft_limit_minus1dbfs(mixed_l);
        stereo_out[i * 2U + 1U] = soft_limit_minus1dbfs(mixed_r);
    }
}

// ============================================================================
// KaraokeMicStudio (WASAPI Shared-Mode Capture + Lock-Free Audio-Thread Mixer)
// ============================================================================

struct KaraokeMicStudio::Impl {
    // Lock-free config mirror read by the audio thread
    std::atomic<bool> cfg_enabled{false};
    std::atomic<float> cfg_mic_gain{1.0f};
    std::atomic<float> cfg_reverb_wet{0.35f};
    std::atomic<float> cfg_echo_wet{0.15f};
    std::atomic<float> cfg_gate_threshold_db{-44.0f};
    std::atomic<bool> cfg_monitor_compression{true};

    // Host audio sample rate written by audio thread, read by capture resampler
    std::atomic<std::uint32_t> host_sample_rate_hz{48000U};
    std::atomic<std::uint32_t> stream_epoch{0U};
    std::atomic<bool> capturing{false};

    // Lock-free mono sample queue (capture thread -> audio thread)
    MonoSpscRingBuffer ring_buffer;

    // Audio-thread-only DSP state (never touched outside mix_into_output_f32)
    KaraokeVocalChain vocal_chain;
    std::uint32_t audio_last_sample_rate{0U};
    std::uint32_t audio_last_epoch{0U};
    bool audio_was_enabled{false};

    // UI/telemetry state (only accessed on capture & UI threads, never audio thread)
    mutable std::mutex telemetry_mutex;
    VocalPitchReading latest_pitch{};
    std::string status_text{"Mic Off"};

    // Lifecycle & worker thread management
    mutable std::mutex lifecycle_mutex;
    HANDLE stop_event{nullptr};
    std::atomic<bool> worker_finished{false};
    std::thread capture_thread;

    void set_status(std::string text) {
        std::lock_guard<std::mutex> lock(telemetry_mutex);
        status_text = std::move(text);
    }

    void publish_pitch(const VocalPitchReading& reading) {
        std::lock_guard<std::mutex> lock(telemetry_mutex);
        latest_pitch = reading;
    }

    void reset_pitch() {
        VocalPitchReading silent{};
        silent.note_name = "--";
        silent.mic_level_db = -96.0f;
        silent.active = false;
        publish_pitch(silent);
    }

    void start_capture_locked() {
        if (capture_thread.joinable()) {
            if (!worker_finished.load(std::memory_order_acquire)) {
                return;
            }
            if (capture_thread.get_id() != std::this_thread::get_id()) {
                capture_thread.join();
            }
        }
        if (!stop_event) {
            stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        } else {
            ResetEvent(stop_event);
        }
        worker_finished.store(false, std::memory_order_release);
        stream_epoch.fetch_add(1U, std::memory_order_release);
        set_status("Starting microphone...");
        capture_thread = std::thread([this]() { capture_loop(); });
    }

    void stop_capture_locked() {
        if (stop_event) {
            SetEvent(stop_event);
        }
        if (capture_thread.joinable()) {
            if (capture_thread.get_id() != std::this_thread::get_id()) {
                capture_thread.join();
            }
        }
        capturing.store(false, std::memory_order_release);
        reset_pitch();
        set_status("Mic Off");
    }

    void capture_loop() {
        const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool need_uninit = SUCCEEDED(com_hr);

        IMMDeviceEnumerator* enumerator = nullptr;
        IMMDevice* device = nullptr;
        IAudioClient* audio_client = nullptr;
        IAudioCaptureClient* capture_client = nullptr;
        WAVEFORMATEX* wfx = nullptr;
        HANDLE capture_event = nullptr;
        bool started = false;

        auto cleanup = [&]() {
            if (started && audio_client) {
                static_cast<void>(audio_client->Stop());
                started = false;
            }
            capturing.store(false, std::memory_order_release);
            if (capture_client) {
                capture_client->Release();
                capture_client = nullptr;
            }
            if (audio_client) {
                audio_client->Release();
                audio_client = nullptr;
            }
            if (wfx) {
                CoTaskMemFree(wfx);
                wfx = nullptr;
            }
            if (device) {
                device->Release();
                device = nullptr;
            }
            if (enumerator) {
                enumerator->Release();
                enumerator = nullptr;
            }
            if (capture_event) {
                CloseHandle(capture_event);
                capture_event = nullptr;
            }
            if (need_uninit) {
                CoUninitialize();
            }
            worker_finished.store(true, std::memory_order_release);
        };

        HRESULT hr = create_mm_device_enumerator(&enumerator);
        if (FAILED(hr) || !enumerator) {
            set_status("Mic unavailable (COM init failed)");
            cleanup();
            return;
        }

        // Prefer eConsole default capture endpoint, with graceful fallback to eCommunications/eMultimedia.
        constexpr std::array<ERole, 3> kCaptureRoles = {eConsole, eCommunications, eMultimedia};
        for (const ERole role : kCaptureRoles) {
            IMMDevice* candidate = nullptr;
            hr = enumerator->GetDefaultAudioEndpoint(eCapture, role, &candidate);
            if (SUCCEEDED(hr) && candidate) {
                device = candidate;
                break;
            }
        }
        if (!device) {
            set_status("No microphone detected");
            cleanup();
            return;
        }

        const std::string mic_name = query_device_friendly_name(device);

        hr = device->Activate(
            __uuidof(IAudioClient),
            CLSCTX_ALL,
            nullptr,
            reinterpret_cast<void**>(&audio_client));
        if (FAILED(hr) || !audio_client) {
            set_status(hr == E_ACCESSDENIED ? "Mic access denied (check Windows privacy)" : "Mic activation failed");
            cleanup();
            return;
        }

        hr = audio_client->GetMixFormat(&wfx);
        if (FAILED(hr) || !wfx) {
            set_status("Mic mix format unavailable");
            cleanup();
            return;
        }

        const CaptureSampleFormat sample_fmt = identify_capture_format(wfx);
        const std::uint32_t mic_rate = wfx->nSamplesPerSec;
        const std::uint32_t mic_channels = wfx->nChannels;
        if (sample_fmt == CaptureSampleFormat::Unknown ||
            mic_rate < kMinSampleRateHz ||
            mic_rate > 384000U ||
            mic_channels == 0U) {
            set_status("Unsupported microphone format");
            cleanup();
            return;
        }

        // Shared-mode 30 ms buffer, preferring event-driven wakeups with polling fallback.
        constexpr REFERENCE_TIME kBufferDuration100Ns = 300000; // 30 ms
        capture_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        bool event_driven = false;
        if (capture_event) {
            hr = audio_client->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                kBufferDuration100Ns,
                0,
                wfx,
                nullptr);
            if (SUCCEEDED(hr)) {
                hr = audio_client->SetEventHandle(capture_event);
                event_driven = SUCCEEDED(hr);
            }
        }
        if (!event_driven) {
            // Re-activate cleanly before polling Initialize if event-driven failed partway.
            if (capture_event) {
                CloseHandle(capture_event);
                capture_event = nullptr;
            }
            audio_client->Release();
            audio_client = nullptr;
            hr = device->Activate(
                __uuidof(IAudioClient),
                CLSCTX_ALL,
                nullptr,
                reinterpret_cast<void**>(&audio_client));
            if (FAILED(hr) || !audio_client) {
                set_status("Mic init failed");
                cleanup();
                return;
            }
            hr = audio_client->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                0U,
                kBufferDuration100Ns,
                0,
                wfx,
                nullptr);
            if (FAILED(hr)) {
                set_status(hr == E_ACCESSDENIED ? "Mic access denied (check Windows privacy)" : "Mic init failed");
                cleanup();
                return;
            }
        }

        hr = audio_client->GetService(
            __uuidof(IAudioCaptureClient),
            reinterpret_cast<void**>(&capture_client));
        if (FAILED(hr) || !capture_client) {
            set_status("Mic capture service unavailable");
            cleanup();
            return;
        }

        hr = audio_client->Start();
        if (FAILED(hr)) {
            set_status("Mic start failed");
            cleanup();
            return;
        }
        started = true;
        capturing.store(true, std::memory_order_release);
        if (!mic_name.empty()) {
            set_status("Mic Live (" + mic_name + ")");
        } else {
            set_status("Mic Live");
        }

        // Pitch analysis rolling window (~55 ms, min 2048 samples)
        const std::size_t pitch_win_len = std::clamp<std::size_t>(
            static_cast<std::size_t>(mic_rate / 18U),
            2048U,
            4096U);
        std::vector<float> pitch_ring(pitch_win_len, 0.0f);
        std::vector<float> pitch_linear(pitch_win_len, 0.0f);
        std::size_t pitch_write_idx = 0U;
        std::size_t pitch_samples_filled = 0U;
        auto last_pitch_time = std::chrono::steady_clock::now();

        // Resampler state (mic_rate -> host_rate)
        std::vector<float> mono_packet;
        std::vector<float> resampled_packet;
        mono_packet.reserve(2048U);
        resampled_packet.reserve(4096U);
        double resamp_pos = 0.0;
        float resamp_prev = 0.0f;
        std::uint32_t last_host_rate = host_sample_rate_hz.load(std::memory_order_relaxed);

        for (;;) {
            if (stop_event && WaitForSingleObject(stop_event, 0U) == WAIT_OBJECT_0) {
                break;
            }

            if (event_driven && stop_event && capture_event) {
                HANDLE waits[2] = {stop_event, capture_event};
                const DWORD wres = WaitForMultipleObjects(2U, waits, FALSE, 50U);
                if (wres == WAIT_OBJECT_0) {
                    break;
                }
            } else if (stop_event) {
                if (WaitForSingleObject(stop_event, 10U) == WAIT_OBJECT_0) {
                    break;
                }
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }

            UINT32 packet_frames = 0U;
            hr = capture_client->GetNextPacketSize(&packet_frames);
            if (FAILED(hr)) {
                set_status("Mic disconnected");
                break;
            }

            while (packet_frames > 0U) {
                BYTE* data = nullptr;
                UINT32 num_frames = 0U;
                DWORD flags = 0U;
                hr = capture_client->GetBuffer(&data, &num_frames, &flags, nullptr, nullptr);
                if (FAILED(hr)) {
                    break;
                }

                decode_capture_packet_to_mono(data, num_frames, flags, sample_fmt, mic_channels, mono_packet);
                static_cast<void>(capture_client->ReleaseBuffer(num_frames));

                if (!mono_packet.empty()) {
                    // Append to rolling pitch analysis buffer
                    for (const float sample : mono_packet) {
                        pitch_ring[pitch_write_idx] = sample;
                        ++pitch_write_idx;
                        if (pitch_write_idx >= pitch_win_len) {
                            pitch_write_idx = 0U;
                        }
                    }
                    pitch_samples_filled = std::min(pitch_win_len, pitch_samples_filled + mono_packet.size());

                    // Resample mic_rate -> host_rate cleanly and push into lock-free ring buffer
                    const std::uint32_t host_rate = std::clamp(
                        host_sample_rate_hz.load(std::memory_order_relaxed),
                        kMinSampleRateHz,
                        kMaxSampleRateHz);
                    if (host_rate != last_host_rate) {
                        resamp_pos = 0.0;
                        resamp_prev = mono_packet.front();
                        last_host_rate = host_rate;
                    }

                    if (mic_rate == host_rate) {
                        ring_buffer.push(mono_packet.data(), mono_packet.size());
                        resamp_prev = mono_packet.back();
                        resamp_pos = 0.0;
                    } else {
                        const double step = static_cast<double>(mic_rate) / static_cast<double>(host_rate);
                        const std::size_t n_in = mono_packet.size();
                        const double limit = static_cast<double>(n_in) - 1.0;
                        resampled_packet.clear();

                        while (resamp_pos <= limit) {
                            const auto idx = static_cast<std::int64_t>(std::floor(resamp_pos));
                            const float frac = static_cast<float>(resamp_pos - static_cast<double>(idx));
                            const float s0 = (idx < 0)
                                ? resamp_prev
                                : mono_packet[static_cast<std::size_t>(idx)];
                            const float s1 = (idx + 1 < static_cast<std::int64_t>(n_in))
                                ? mono_packet[static_cast<std::size_t>(idx + 1)]
                                : mono_packet[n_in - 1U];
                            resampled_packet.push_back(s0 + frac * (s1 - s0));
                            resamp_pos += step;
                        }

                        resamp_prev = mono_packet[n_in - 1U];
                        resamp_pos -= static_cast<double>(n_in);

                        if (!resampled_packet.empty()) {
                            ring_buffer.push(resampled_packet.data(), resampled_packet.size());
                        }
                    }
                }

                hr = capture_client->GetNextPacketSize(&packet_frames);
                if (FAILED(hr)) {
                    break;
                }
            }

            // Run YIN vocal pitch detector at ~15 Hz (every 66 ms) on the capture thread.
            const auto now = std::chrono::steady_clock::now();
            if (pitch_samples_filled >= 1024U &&
                std::chrono::duration_cast<std::chrono::milliseconds>(now - last_pitch_time).count() >= 66) {
                last_pitch_time = now;
                const std::size_t tail_count = pitch_win_len - pitch_write_idx;
                std::memcpy(pitch_linear.data(), pitch_ring.data() + pitch_write_idx, tail_count * sizeof(float));
                if (pitch_write_idx > 0U) {
                    std::memcpy(
                        pitch_linear.data() + tail_count,
                        pitch_ring.data(),
                        pitch_write_idx * sizeof(float));
                }
                const VocalPitchReading reading =
                    detect_vocal_pitch_yin(pitch_linear.data(), pitch_win_len, mic_rate);
                publish_pitch(reading);
            }
        }

        cleanup();
    }
};

KaraokeMicStudio::KaraokeMicStudio()
    : impl_(std::make_unique<Impl>()) {}

KaraokeMicStudio::~KaraokeMicStudio() {
    stop();
    if (impl_ && impl_->stop_event) {
        CloseHandle(impl_->stop_event);
        impl_->stop_event = nullptr;
    }
}

void KaraokeMicStudio::set_config(const KaraokeMicConfig& raw_cfg) {
    const KaraokeMicConfig cfg = sanitize_mic_config(raw_cfg);

    impl_->cfg_mic_gain.store(cfg.mic_gain, std::memory_order_relaxed);
    impl_->cfg_reverb_wet.store(cfg.reverb_wet, std::memory_order_relaxed);
    impl_->cfg_echo_wet.store(cfg.echo_wet, std::memory_order_relaxed);
    impl_->cfg_gate_threshold_db.store(cfg.gate_threshold_db, std::memory_order_relaxed);
    impl_->cfg_monitor_compression.store(cfg.monitor_compression, std::memory_order_relaxed);
    impl_->cfg_enabled.store(cfg.enabled, std::memory_order_release);

    std::lock_guard<std::mutex> lock(impl_->lifecycle_mutex);
    if (cfg.enabled) {
        impl_->start_capture_locked();
    } else {
        impl_->stop_capture_locked();
    }
}

KaraokeMicConfig KaraokeMicStudio::get_config() const {
    KaraokeMicConfig cfg{};
    cfg.enabled = impl_->cfg_enabled.load(std::memory_order_acquire);
    cfg.mic_gain = impl_->cfg_mic_gain.load(std::memory_order_relaxed);
    cfg.reverb_wet = impl_->cfg_reverb_wet.load(std::memory_order_relaxed);
    cfg.echo_wet = impl_->cfg_echo_wet.load(std::memory_order_relaxed);
    cfg.gate_threshold_db = impl_->cfg_gate_threshold_db.load(std::memory_order_relaxed);
    cfg.monitor_compression = impl_->cfg_monitor_compression.load(std::memory_order_relaxed);
    return cfg;
}

void KaraokeMicStudio::stop() {
    if (!impl_) {
        return;
    }
    impl_->cfg_enabled.store(false, std::memory_order_release);
    std::lock_guard<std::mutex> lock(impl_->lifecycle_mutex);
    impl_->stop_capture_locked();
}

bool KaraokeMicStudio::is_capturing() const noexcept {
    return impl_ && impl_->capturing.load(std::memory_order_acquire);
}

void KaraokeMicStudio::mix_into_output_f32(
    float* interleaved_out,
    std::size_t frames,
    std::uint32_t channels,
    std::uint32_t sample_rate_hz) noexcept {
    if (!impl_ || !interleaved_out || frames == 0U || channels == 0U || sample_rate_hz == 0U) {
        return;
    }

    const std::uint32_t clamped_fs = std::clamp(sample_rate_hz, kMinSampleRateHz, kMaxSampleRateHz);
    impl_->host_sample_rate_hz.store(clamped_fs, std::memory_order_relaxed);

    const bool enabled = impl_->cfg_enabled.load(std::memory_order_acquire);
    if (!enabled) {
        if (impl_->audio_was_enabled) {
            impl_->ring_buffer.discard_all_consumer();
            impl_->vocal_chain.reset();
            impl_->audio_was_enabled = false;
        }
        return;
    }

    if (impl_->audio_last_sample_rate != clamped_fs) {
        impl_->vocal_chain.prepare(clamped_fs);
        impl_->audio_last_sample_rate = clamped_fs;
    }

    const std::uint32_t epoch = impl_->stream_epoch.load(std::memory_order_acquire);
    if (epoch != impl_->audio_last_epoch) {
        impl_->ring_buffer.discard_all_consumer();
        impl_->vocal_chain.reset();
        impl_->audio_last_epoch = epoch;
    }
    impl_->audio_was_enabled = true;

    KaraokeMicConfig cfg{};
    cfg.enabled = true;
    cfg.mic_gain = impl_->cfg_mic_gain.load(std::memory_order_relaxed);
    cfg.reverb_wet = impl_->cfg_reverb_wet.load(std::memory_order_relaxed);
    cfg.echo_wet = impl_->cfg_echo_wet.load(std::memory_order_relaxed);
    cfg.gate_threshold_db = impl_->cfg_gate_threshold_db.load(std::memory_order_relaxed);
    cfg.monitor_compression = impl_->cfg_monitor_compression.load(std::memory_order_relaxed);

    // Keep monitoring latency crisp: cap ring backlog to ~90 ms, trim back to ~20 ms on drift.
    const std::size_t max_latency = std::max<std::size_t>(2048U, static_cast<std::size_t>(clamped_fs / 11U));
    const std::size_t target_latency = std::max<std::size_t>(512U, static_cast<std::size_t>(clamped_fs / 50U));

    constexpr std::size_t kChunkFrames = 256U;
    std::array<float, kChunkFrames> mono_chunk{};
    std::array<float, kChunkFrames * 2U> stereo_chunk{};

    std::size_t processed = 0U;
    while (processed < frames) {
        const std::size_t n = std::min(kChunkFrames, frames - processed);
        const std::size_t got = impl_->ring_buffer.pop(mono_chunk.data(), n, max_latency, target_latency);
        if (got < n) {
            std::fill(mono_chunk.begin() + static_cast<std::ptrdiff_t>(got),
                      mono_chunk.begin() + static_cast<std::ptrdiff_t>(n),
                      0.0f);
        }

        impl_->vocal_chain.process_mono_to_stereo(mono_chunk.data(), stereo_chunk.data(), n, cfg);

        float* out_ptr = interleaved_out + processed * static_cast<std::size_t>(channels);
        if (channels == 1U) {
            for (std::size_t f = 0; f < n; ++f) {
                out_ptr[f] += 0.5f * (stereo_chunk[f * 2U + 0U] + stereo_chunk[f * 2U + 1U]);
            }
        } else {
            const std::size_t ch_stride = static_cast<std::size_t>(channels);
            for (std::size_t f = 0; f < n; ++f) {
                // Mix cleanly into L/R (ch 0 & ch 1) only; leave Center, Atmos LFE (ch 3), and surrounds untouched.
                out_ptr[f * ch_stride + 0U] += stereo_chunk[f * 2U + 0U];
                out_ptr[f * ch_stride + 1U] += stereo_chunk[f * 2U + 1U];
            }
        }

        processed += n;
    }
}

VocalPitchReading KaraokeMicStudio::get_pitch_reading() const {
    std::lock_guard<std::mutex> lock(impl_->telemetry_mutex);
    return impl_->latest_pitch;
}

std::string KaraokeMicStudio::get_mic_status_text() const {
    std::lock_guard<std::mutex> lock(impl_->telemetry_mutex);
    return impl_->status_text;
}

} // namespace betteram::win
