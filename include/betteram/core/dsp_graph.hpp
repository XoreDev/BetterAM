#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace betteram::core {

enum class BiquadType : std::uint8_t {
    Bypass = 0,
    Peaking = 1,
    LowShelf = 2,
    HighShelf = 3,
    HighPass = 4,
    LowPass = 5,
};

struct EqBandSpec {
    BiquadType type{BiquadType::Bypass};
    double freq_hz{1000.0};
    double q{0.7071};
    double gain_db{0.0};
};

constexpr std::size_t kMaxEqBands = 10;

struct DspProfile {
    std::string id;
    std::string name;
    bool eq_enabled{false};
    std::array<EqBandSpec, kMaxEqBands> bands{};
    double preamp_db{0.0};
    bool crossfeed_enabled{false};     // Bauer / BS2B headphone crossfeed
    bool iso226_loudness_enabled{false};
    double volume_attenuation_db{0.0}; // 0.0 = reference level, negative = quieter listening
    bool atmos_leveler_enabled{false};
    double atmos_gain_db{0.0};         // Computed BS.1770 Atmos-to-stereo match gain
    bool true_peak_limiter_enabled{true};
    double ceiling_dbtp{-0.3};
};

// Built-in offline AutoEQ & acoustic curve catalog (device-aware switching).
[[nodiscard]] std::vector<DspProfile> builtin_autoeq_profiles();
[[nodiscard]] std::optional<DspProfile> match_profile_for_device_name(std::string_view endpoint_name);

// Real-time audio telemetry frame published over lock-free SPSC ring buffer.
struct AudioTelemetryFrame {
    float peak_l{0.0f};
    float peak_r{0.0f};
    float rms_l{0.0f};
    float rms_r{0.0f};
    float momentary_lufs{-70.0f};
    float phase_correlation{1.0f}; // [-1, +1]
    float low_energy{0.0f};        // [0, 1] smoothed bass energy for reactive shaders
    std::uint64_t sequence{0};
};

// Single-Producer Single-Consumer lock-free ring buffer (zero locks, zero allocations).
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324) // Intentional cache-line padding to prevent false sharing
#endif
template <std::size_t Capacity>
class LockFreeTelemetryRing {
    static_assert((Capacity & (Capacity - 1)) == 0, "Capacity must be a power of two");

public:
    bool try_push(const AudioTelemetryFrame& frame) noexcept {
        const std::size_t w = write_idx_.load(std::memory_order_relaxed);
        const std::size_t next = (w + 1u) & (Capacity - 1u);
        if (next == read_idx_.load(std::memory_order_acquire)) {
            return false;
        }
        slots_[w] = frame;
        write_idx_.store(next, std::memory_order_release);
        return true;
    }

    bool try_pop(AudioTelemetryFrame& out) noexcept {
        const std::size_t r = read_idx_.load(std::memory_order_relaxed);
        if (r == write_idx_.load(std::memory_order_acquire)) {
            return false;
        }
        out = slots_[r];
        read_idx_.store((r + 1u) & (Capacity - 1u), std::memory_order_release);
        return true;
    }

private:
    std::array<AudioTelemetryFrame, Capacity> slots_{};
    alignas(64) std::atomic<std::size_t> write_idx_{0};
    alignas(64) std::atomic<std::size_t> read_idx_{0};
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif

enum class SignalPathHealth : std::uint8_t {
    Clean = 0,
    ResamplingWarning = 1, // e.g. 192 kHz Hi-Res squeezed into 48 kHz Windows mixer
    Unknown = 2,
};

struct StreamFormatInfo {
    std::string codec;             // e.g. "ALAC Lossless", "Dolby Atmos", "AAC"
    std::uint32_t sample_rate_hz{0};
    std::uint16_t bit_depth{0};    // 0 = unknown
    std::uint16_t channels{2};
    bool is_spatial_atmos{false};
};

struct SignalPathReport {
    StreamFormatInfo source{};
    StreamFormatInfo output_endpoint{};
    std::string endpoint_name;
    double momentary_lufs{-70.0};
    double applied_preamp_db{0.0};
    double applied_atmos_gain_db{0.0};
    std::vector<std::string> active_dsp_stages;
    SignalPathHealth health{SignalPathHealth::Unknown};
    std::string health_summary;
};

[[nodiscard]] SignalPathReport build_signal_path_report(
    const StreamFormatInfo& source,
    const StreamFormatInfo& output_endpoint,
    std::string_view endpoint_name,
    const DspProfile& active_profile,
    double momentary_lufs);

// BS.1770-4 Atmos-to-stereo gain recommendation with soft knee & safety cap.
[[nodiscard]] double compute_atmos_match_gain_db(
    double measured_atmos_lufs,
    double target_stereo_lufs = -14.0,
    double max_boost_db = 9.0) noexcept;

// Zero-allocation, lock-free real-time stereo audio DSP processor.
class RealTimeDspGraph {
public:
    RealTimeDspGraph() noexcept = default;

    // Configure sample rate (call off audio thread when stream opens/changes).
    void prepare(double sample_rate_hz) noexcept;

    // Publish a new DSP profile from any control/UI thread (lock-free double-buffered).
    // Audio thread picks it up smoothly with a clickless 15 ms crossfade.
    void stage_profile(const DspProfile& profile) noexcept;

    // REAL-TIME AUDIO CALLBACK: zero allocations, zero mutexes, zero syscalls.
    // Processes interleaved float32 stereo frames in place.
    void process_interleaved_stereo(float* interleaved_lr, std::size_t frame_count) noexcept;

    [[nodiscard]] bool pop_telemetry(AudioTelemetryFrame& out) noexcept {
        return telemetry_.try_pop(out);
    }

    [[nodiscard]] double sample_rate() const noexcept { return sample_rate_hz_.load(std::memory_order_acquire); }

private:
    struct BiquadCoeffs {
        double b0{1.0}, b1{0.0}, b2{0.0};
        double a1{0.0}, a2{0.0};
    };

    struct BiquadState {
        double z1{0.0}, z2{0.0};
        void reset() noexcept { z1 = 0.0; z2 = 0.0; }
        double tick(double x, const BiquadCoeffs& c) noexcept {
            const double y = c.b0 * x + z1;
            double nz1 = c.b1 * x - c.a1 * y + z2;
            double nz2 = c.b2 * x - c.a2 * y;
            z1 = (nz1 > -1e-24 && nz1 < 1e-24) ? 0.0 : nz1;
            z2 = (nz2 > -1e-24 && nz2 < 1e-24) ? 0.0 : nz2;
            return y;
        }
    };

    // Heap-free POD snapshot of DspProfile so prepare(new_fs) can recompile biquad coefficients
    // on sample-rate switches (e.g. 48 kHz <-> 192 kHz) with ZERO allocations and ZERO locks.
    struct RawProfileParams {
        bool eq_enabled{false};
        std::array<EqBandSpec, kMaxEqBands> bands{};
        double preamp_db{0.0};
        bool crossfeed_enabled{false};
        bool iso226_loudness_enabled{false};
        double volume_attenuation_db{0.0};
        bool atmos_leveler_enabled{false};
        double atmos_gain_db{0.0};
        bool true_peak_limiter_enabled{false};
        double ceiling_dbtp{-0.3};
    };

    struct CompiledParamBlock {
        RawProfileParams raw{};
        double compiled_sample_rate_hz{48000.0};
        bool eq_enabled{false};
        std::array<BiquadCoeffs, kMaxEqBands> eq_bands{};
        bool iso_enabled{false};
        BiquadCoeffs iso_low{};
        BiquadCoeffs iso_high{};
        bool crossfeed_enabled{false};
        BiquadCoeffs xf_lowpass{};
        double xf_cross_gain{0.0};
        double xf_direct_gain{1.0};
        double linear_gain{1.0};
        bool limiter_enabled{false};
        double ceiling_linear{0.9660508789}; // -0.3 dBTP
        std::uint64_t generation{0};
    };

    static BiquadCoeffs design_biquad(const EqBandSpec& spec, double fs) noexcept;
    static void compile_raw_into(const RawProfileParams& raw, double fs, CompiledParamBlock& dst, std::uint64_t gen) noexcept;
    void compile_into(const DspProfile& profile, CompiledParamBlock& dst, std::uint64_t gen) const noexcept;

    std::atomic<double> sample_rate_hz_{48000.0};

    // Lock-free double-buffered staged parameter slots (writer writes inactive slot, flips atomic index).
    std::array<CompiledParamBlock, 2> staged_slots_{};
    std::atomic<std::uint32_t> staged_active_idx_{0};
    std::atomic<std::uint64_t> staged_generation_{0};

    // Audio-thread-exclusive state:
    CompiledParamBlock current_params_{};
    CompiledParamBlock prev_params_{};
    std::size_t crossfade_remaining_{0};
    std::size_t crossfade_total_{720}; // 15 ms at 48 kHz

    std::array<BiquadState, kMaxEqBands> eq_state_l_{};
    std::array<BiquadState, kMaxEqBands> eq_state_r_{};
    BiquadState iso_low_l_{}, iso_low_r_{};
    BiquadState iso_high_l_{}, iso_high_r_{};
    BiquadState xf_l_{}, xf_r_{};

    // BS.1770 K-weighting filter state
    BiquadCoeffs kweight_shelf_{};
    BiquadCoeffs kweight_hp_{};
    BiquadState kw1_l_{}, kw1_r_{};
    BiquadState kw2_l_{}, kw2_r_{};

    // 4x oversampled cubic Hermite true-peak limiter state
    std::array<double, 4> hist_l_{};
    std::array<double, 4> hist_r_{};
    double limiter_gain_{1.0};

    double smoothed_low_energy_{0.0};
    std::uint64_t telemetry_seq_{0};
    LockFreeTelemetryRing<64> telemetry_{};
};

} // namespace betteram::core
