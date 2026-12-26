#pragma once

#include <complex>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace betteram::core {

// ============================================================================
// 1. Model Specifications & Modes
// ============================================================================

enum class SingEngineMode : std::uint8_t {
    InstantDsp = 0,
    NeuralVocFt = 1,
    NeuralInstHq = 2,
};

struct NeuralSingModelSpec {
    std::uint32_t fft_size{7680u};
    std::uint32_t fft_hop{1024u};
    std::uint32_t bins{3072u};
    std::uint32_t frames{256u};
    std::uint32_t cleared_low_bins{3u};
    float compensate{1.021f};
    double hop_seconds{0.25};
    std::uint32_t model_rate{44100u};
    bool outputs_vocals{true};
    const char* filename{"UVR-MDX-NET-Voc_FT.onnx"};

    [[nodiscard]] constexpr std::size_t chunk_samples() const noexcept {
        return static_cast<std::size_t>(fft_hop) * static_cast<std::size_t>(frames - 1u);
    }

    [[nodiscard]] constexpr std::size_t tensor_elements() const noexcept {
        return 4u * static_cast<std::size_t>(bins) * static_cast<std::size_t>(frames);
    }
};

inline constexpr NeuralSingModelSpec kVocFtSpec{
    7680u,
    1024u,
    3072u,
    256u,
    3u,
    1.021f,
    0.25,
    44100u,
    true,
    "UVR-MDX-NET-Voc_FT.onnx",
};

inline constexpr NeuralSingModelSpec kInstHqSpec{
    6144u,
    1024u,
    3072u,
    256u,
    0u,
    1.035f,
    0.25,
    44100u,
    false,
    "UVR-MDX-NET-Inst_HQ_3.onnx",
};

[[nodiscard]] constexpr const NeuralSingModelSpec& model_spec_for_mode(SingEngineMode mode) noexcept {
    return (mode == SingEngineMode::NeuralInstHq) ? kInstHqSpec : kVocFtSpec;
}

// ============================================================================
// 2. Fast Mixed-Radix Real FFT / IFFT (Supports 7680, 6144, and 2^a * 3^b * 5^c)
// ============================================================================

class MixedRadixRealFft {
public:
    MixedRadixRealFft() = default;
    explicit MixedRadixRealFft(std::size_t fft_size);

    void configure(std::size_t fft_size);

    [[nodiscard]] std::size_t size() const noexcept { return n_; }
    [[nodiscard]] std::size_t spectrum_bins() const noexcept { return (n_ / 2u) + 1u; }
    [[nodiscard]] bool is_configured() const noexcept { return n_ >= 2u; }

    // Real-to-complex forward FFT: time_in[N] -> freq_out[N/2 + 1].
    void forward(const float* time_in, std::complex<float>* freq_out);

    // Complex-to-real inverse FFT (normalized by 1/N): freq_in[N/2 + 1] -> time_out[N].
    void inverse(const std::complex<float>* freq_in, float* time_out);

private:
    struct Stage {
        std::size_t radix{2u};
        std::size_t m{1u};
        std::size_t s{1u};
        std::vector<std::complex<float>> twiddles;
    };

    void complex_fft(bool inverse_transform);

    std::size_t n_{0u};
    std::size_t half_n_{0u};
    std::vector<Stage> stages_;
    std::vector<std::complex<float>> real_twiddles_;
    std::vector<std::complex<float>> buf_a_;
    std::vector<std::complex<float>> buf_b_;
};

// ============================================================================
// 3. Periodic Hann STFT / ISTFT (Exact torch.stft center-reflect convention)
// ============================================================================

class MdxStft {
public:
    MdxStft() = default;
    explicit MdxStft(const NeuralSingModelSpec& spec);

    void configure(const NeuralSingModelSpec& spec);
    [[nodiscard]] const NeuralSingModelSpec& spec() const noexcept { return spec_; }

    // Interleaved stereo [frames_count * 2] -> planar tensor [1, 4, bins, frames]
    // Layout: plane 0 = L_real, plane 1 = L_imag, plane 2 = R_real, plane 3 = R_imag.
    void forward(
        const float* interleaved_lr,
        std::size_t frames_count,
        float* out_tensor_1x4xBxF);

    // Planar stereo L[frames_count], R[frames_count] -> planar tensor [1, 4, bins, frames].
    void forward_planar(
        const float* in_l,
        const float* in_r,
        std::size_t frames_count,
        float* out_tensor_1x4xBxF);

    // Incremental planar STFT when input shifted left by `shift_frames * fft_hop` samples:
    // preserves interior frames bit-exactly via memmove and computes only changed/boundary frames (~13x faster).
    void forward_planar_shifted(
        const float* in_l,
        const float* in_r,
        std::size_t frames_count,
        float* in_out_tensor_1x4xBxF,
        std::size_t shift_frames);

    // Planar tensor [1, 4, bins, frames] -> interleaved stereo [frames_count * 2].
    // Optional clear_low_bins zeroes frequency bins [0 .. clear_low_bins - 1] before ISTFT.
    void inverse(
        const float* in_tensor_1x4xBxF,
        float* out_interleaved_lr,
        std::size_t frames_count,
        std::uint32_t clear_low_bins = 0u);

    // Planar tensor [1, 4, bins, frames] -> planar stereo L[frames_count], R[frames_count].
    void inverse_planar(
        const float* in_tensor_1x4xBxF,
        float* out_l,
        float* out_r,
        std::size_t frames_count,
        std::uint32_t clear_low_bins = 0u);

    // Partial-range planar ISTFT computing only STFT frames overlapping [out_start .. out_end) (~12x faster, bit-exact).
    void inverse_planar_range(
        const float* in_tensor_1x4xBxF,
        float* out_l,
        float* out_r,
        std::size_t frames_count,
        std::size_t out_start,
        std::size_t out_end,
        std::uint32_t clear_low_bins = 0u);

private:
    void forward_channel(
        const float* channel_in,
        std::size_t frames_count,
        float* real_plane,
        float* imag_plane,
        std::size_t shift_frames = 0u);

    void inverse_channel(
        const float* real_plane,
        const float* imag_plane,
        float* channel_out,
        std::size_t frames_count,
        std::uint32_t clear_low_bins,
        std::size_t out_start = 0u,
        std::size_t out_end = 0u);

    NeuralSingModelSpec spec_{};
    MixedRadixRealFft fft_{};
    std::vector<float> window_;
    std::vector<float> padded_buf_;
    std::vector<float> frame_buf_;
    std::vector<std::complex<float>> spec_buf_;
    std::vector<float> ola_buf_;
    std::vector<float> win_sq_buf_;
};

// ============================================================================
// 4. High-Quality Windowed-Sinc Stereo Resampler (Zero-copy bypass on equal rate)
// ============================================================================

class StereoResampler {
public:
    StereoResampler() = default;
    StereoResampler(std::uint32_t in_rate_hz, std::uint32_t out_rate_hz);

    void configure(std::uint32_t in_rate_hz, std::uint32_t out_rate_hz);
    void reset() noexcept;

    [[nodiscard]] bool is_bypass() const noexcept { return in_rate_hz_ == out_rate_hz_; }
    [[nodiscard]] std::uint32_t in_rate_hz() const noexcept { return in_rate_hz_; }
    [[nodiscard]] std::uint32_t out_rate_hz() const noexcept { return out_rate_hz_; }

    // Streaming interleaved stereo resample. Overwrites out_lr with produced interleaved
    // stereo samples and returns the number of output stereo frames.
    std::size_t process(
        const float* in_lr,
        std::size_t in_frames,
        std::vector<float>& out_lr);

    // Stateless zero-phase block resample (reflect/clamp boundary, zero group delay).
    // Returns the number of output stereo frames written into out_lr.
    static std::size_t resample_block(
        const float* in_lr,
        std::size_t in_frames,
        std::uint32_t in_rate_hz,
        std::uint32_t out_rate_hz,
        std::vector<float>& out_lr);

private:
    void rebuild_table();

    std::uint32_t in_rate_hz_{44100u};
    std::uint32_t out_rate_hz_{44100u};
    double step_ratio_{1.0};
    double frac_pos_{0.0};
    int half_width_{8};
    int taps_{16};
    static constexpr int kNumPhases = 256;
    std::vector<float> phase_table_;
    std::vector<float> history_lr_;
    std::vector<float> work_lr_;
};

// ============================================================================
// 5. Dynamic ONNX Runtime + DirectML GPU Vocal Separation Model
// ============================================================================

class INeuralVocalModel {
public:
    virtual ~INeuralVocalModel() = default;

    // Runs [1, 4, bins, frames] -> [1, 4, bins, frames] spectral inference.
    virtual bool run(const float* in_spec, float* out_spec) = 0;

    [[nodiscard]] virtual const NeuralSingModelSpec& spec() const noexcept = 0;
    [[nodiscard]] virtual std::string provider_name() const = 0;
    [[nodiscard]] virtual bool is_gpu() const noexcept = 0;
};

class OnnxDirectMlVocalModel final : public INeuralVocalModel {
public:
    OnnxDirectMlVocalModel();
    ~OnnxDirectMlVocalModel() override;

    OnnxDirectMlVocalModel(const OnnxDirectMlVocalModel&) = delete;
    OnnxDirectMlVocalModel& operator=(const OnnxDirectMlVocalModel&) = delete;
    OnnxDirectMlVocalModel(OnnxDirectMlVocalModel&&) noexcept;
    OnnxDirectMlVocalModel& operator=(OnnxDirectMlVocalModel&&) noexcept;

    bool load(
        const std::filesystem::path& model_path,
        const NeuralSingModelSpec& spec,
        const std::filesystem::path& runtime_dir = {},
        std::string* error_out = nullptr);

    void unload() noexcept;
    [[nodiscard]] bool is_loaded() const noexcept;

    bool run(const float* in_spec, float* out_spec) override;
    [[nodiscard]] const NeuralSingModelSpec& spec() const noexcept override;
    [[nodiscard]] std::string provider_name() const override;
    [[nodiscard]] bool is_gpu() const noexcept override;

    [[nodiscard]] static std::filesystem::path default_models_dir();
    [[nodiscard]] static std::filesystem::path find_onnxruntime_dll(
        const std::filesystem::path& preferred_dir = {});

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ============================================================================
// 6. Real-Time Karaoke Key / Pitch Transposer (Zero-Tempo-Drift Signalsmith)
// ============================================================================

class KaraokePitchShifter {
public:
    KaraokePitchShifter();
    ~KaraokePitchShifter();

    KaraokePitchShifter(const KaraokePitchShifter&) = delete;
    KaraokePitchShifter& operator=(const KaraokePitchShifter&) = delete;
    KaraokePitchShifter(KaraokePitchShifter&&) noexcept;
    KaraokePitchShifter& operator=(KaraokePitchShifter&&) noexcept;

    void prepare(std::uint32_t sample_rate_hz);
    void reset() noexcept;

    // Transposes stereo interleaved audio in-place by pitch_semitones (clamped to [-12, +12]).
    // Performs 100% zero-copy bypass when pitch_semitones == 0 and transition ramp is settled.
    void process_stereo_f32(
        float* interleaved_lr,
        std::size_t frames,
        std::uint32_t sample_rate_hz,
        int pitch_semitones) noexcept;

    [[nodiscard]] int latency_samples() const noexcept;
    [[nodiscard]] bool is_bypassed() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ============================================================================
// 7. Seamless Hybrid Lock-Free Streaming Separator + Pitch Shifter
// ============================================================================

struct NeuralSingParams {
    bool enabled{false};
    SingEngineMode mode{SingEngineMode::InstantDsp};
    float vocal_gain{0.15f};
    float inst_gain{1.0f};
    int pitch_semitones{0};
};

struct NeuralSingTelemetry {
    bool neural_active{false};
    bool model_loaded{false};
    bool gpu_directml{false};
    float last_inference_ms{0.0f};
    std::uint64_t windows_processed{0u};
    std::uint64_t underrun_count{0u};
    std::string provider_name;
    std::string model_name;
    std::string status_text;
};

class NeuralSingStream {
public:
    NeuralSingStream();
    ~NeuralSingStream();

    NeuralSingStream(const NeuralSingStream&) = delete;
    NeuralSingStream& operator=(const NeuralSingStream&) = delete;

    // Optional pre-allocation for audio-thread zero-allocation startup.
    void prepare(std::uint32_t sample_rate_hz);

    // Resets streaming buffers, filters, and pitch shifter state.
    void reset();

    // Injects a custom neural model (useful for deterministic unit testing or custom loaders).
    void set_model(std::shared_ptr<INeuralVocalModel> model);

    // Unloads any currently active neural model.
    void clear_model();

    // Loads UVR-MDX-NET-Voc_FT.onnx or UVR-MDX-NET-Inst_HQ_3.onnx from models_dir
    // (defaults to %USERPROFILE%\.betteram\models when models_dir is empty).
    bool load_model_from_disk(
        SingEngineMode mode,
        const std::filesystem::path& models_dir = {},
        std::string* error_out = nullptr);

    // Lock-free audio-thread notification when WASAPI delivers a silent/paused buffer.
    // Immediately flushes buffered delayed neural stems so no stale beat plays during pauses.
    void notify_silence_or_pause() noexcept;

    // Lock-free, real-time audio-thread processing entry point.
    void process_stereo_f32(
        float* interleaved_lr,
        std::size_t frames,
        std::uint32_t sample_rate_hz,
        const NeuralSingParams& params) noexcept;

    [[nodiscard]] NeuralSingTelemetry telemetry() const;

    // Blocks the calling (non-audio) thread until windows_processed >= target_windows or timeout.
    bool wait_for_windows(std::uint64_t target_windows, std::uint32_t timeout_ms) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace betteram::core
