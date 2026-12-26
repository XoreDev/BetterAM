#include "betteram/core/neural_sing_engine.hpp"
#include "test_framework.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <numbers>
#include <string>
#include <vector>

namespace {

using namespace betteram::core;

constexpr double kTwoPi = 2.0 * std::numbers::pi_v<double>;

double single_freq_amplitude(
    const float* interleaved_lr,
    std::size_t start_frame,
    std::size_t num_frames,
    std::size_t channel,
    double freq_hz,
    double fs_hz) {
    if (num_frames == 0u) {
        return 0.0;
    }
    double re = 0.0;
    double im = 0.0;
    const double w = kTwoPi * freq_hz / fs_hz;
    for (std::size_t i = 0u; i < num_frames; ++i) {
        const double x = static_cast<double>(interleaved_lr[(start_frame + i) * 2u + channel]);
        const double phase = w * static_cast<double>(i);
        re += x * std::cos(phase);
        im -= x * std::sin(phase);
    }
    return (2.0 / static_cast<double>(num_frames)) * std::sqrt(re * re + im * im);
}

double ratio_to_db(double a, double b) {
    return 20.0 * std::log10(std::max(1e-9, a) / std::max(1e-9, b));
}

// Deterministic spectral band-pass mock model for verifying NeuralSingStream lock-free
// streaming, gain mixing, and both Voc_FT (outputs_vocals=true) and Inst_HQ (outputs_vocals=false).
class MockBandVocalModel final : public INeuralVocalModel {
public:
    MockBandVocalModel(
        NeuralSingModelSpec spec,
        std::uint32_t pass_bin_lo,
        std::uint32_t pass_bin_hi)
        : spec_(spec),
          pass_bin_lo_(pass_bin_lo),
          pass_bin_hi_(pass_bin_hi) {}

    bool run(const float* in_spec, float* out_spec) override {
        if (in_spec == nullptr || out_spec == nullptr) {
            return false;
        }
        const std::size_t bins = static_cast<std::size_t>(spec_.bins);
        const std::size_t frames = static_cast<std::size_t>(spec_.frames);
        const std::size_t plane_stride = bins * frames;
        const float inv_comp = 1.0f / std::max(1e-6f, spec_.compensate);

        for (std::size_t p = 0u; p < 4u; ++p) {
            const float* src_plane = in_spec + p * plane_stride;
            float* dst_plane = out_spec + p * plane_stride;
            for (std::size_t b = 0u; b < bins; ++b) {
                const bool in_band = (b >= pass_bin_lo_ && b <= pass_bin_hi_);
                const bool keep = spec_.outputs_vocals ? in_band : !in_band;
                const std::size_t row = b * frames;
                if (keep) {
                    for (std::size_t t = 0u; t < frames; ++t) {
                        dst_plane[row + t] = src_plane[row + t] * inv_comp;
                    }
                } else {
                    for (std::size_t t = 0u; t < frames; ++t) {
                        dst_plane[row + t] = 0.0f;
                    }
                }
            }
        }
        return true;
    }

    [[nodiscard]] const NeuralSingModelSpec& spec() const noexcept override { return spec_; }
    [[nodiscard]] std::string provider_name() const override { return "Mock Neural"; }
    [[nodiscard]] bool is_gpu() const noexcept override { return false; }

private:
    NeuralSingModelSpec spec_{};
    std::uint32_t pass_bin_lo_{0u};
    std::uint32_t pass_bin_hi_{0u};
};

} // namespace

// ============================================================================
// Test 1: Mixed-Radix Real FFT / IFFT Round-Trip (N=7680 & N=6144) + Speed
// ============================================================================

BETTERAM_TEST(mixed_radix_real_fft_7680_and_6144_roundtrip_and_speed) {
    const std::size_t sizes[2] = {7680u, 6144u};
    for (const std::size_t n : sizes) {
        MixedRadixRealFft fft(n);
        BETTERAM_CHECK_EQ(fft.size(), n);
        BETTERAM_CHECK_EQ(fft.spectrum_bins(), n / 2u + 1u);

        std::vector<float> input(n, 0.0f);
        for (std::size_t i = 0u; i < n; ++i) {
            const double t = static_cast<double>(i) / static_cast<double>(n);
            input[i] = static_cast<float>(
                0.15 +
                0.50 * std::cos(kTwoPi * 17.0 * t) +
                0.30 * std::sin(kTwoPi * 123.0 * t + 0.4) +
                0.20 * std::cos(kTwoPi * 1021.0 * t - 0.8));
        }

        std::vector<std::complex<float>> spec(fft.spectrum_bins());
        std::vector<float> recon(n, 0.0f);

        fft.forward(input.data(), spec.data());

        // Verify analytical DC and bin 17 magnitudes.
        BETTERAM_CHECK_NEAR(spec[0].real(), 0.15 * static_cast<double>(n), 1e-2);
        BETTERAM_CHECK_NEAR(std::abs(spec[17]), 0.25 * static_cast<double>(n), 1e-2);

        fft.inverse(spec.data(), recon.data());

        double max_err = 0.0;
        for (std::size_t i = 0u; i < n; ++i) {
            max_err = std::max(max_err, std::abs(static_cast<double>(recon[i] - input[i])));
        }
        BETTERAM_CHECK(max_err < 1e-5);
    }

    // Speed check: 256 frames of N=7680 must complete quickly.
    MixedRadixRealFft fft7680(7680u);
    std::vector<float> frame(7680u, 0.25f);
    std::vector<std::complex<float>> out(fft7680.spectrum_bins());
    const auto t0 = std::chrono::steady_clock::now();
    for (int f = 0; f < 256; ++f) {
        fft7680.forward(frame.data(), out.data());
    }
    const auto t1 = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    std::cout << "[INFO] MixedRadixRealFft(7680) x 256 frames: " << ms << " ms\n";
    BETTERAM_CHECK(ms < 5000.0);
}

// ============================================================================
// Test 2: Periodic Hann STFT / ISTFT Perfect Reconstruction
// ============================================================================

BETTERAM_TEST(mdx_stft_istft_perfect_reconstruction_both_specs) {
    const NeuralSingModelSpec specs[2] = {kVocFtSpec, kInstHqSpec};
    for (const NeuralSingModelSpec& spec : specs) {
        MdxStft stft(spec);
        const std::size_t frames = spec.chunk_samples();
        const double fs = static_cast<double>(spec.model_rate);

        std::vector<float> input_lr(frames * 2u, 0.0f);
        for (std::size_t i = 0u; i < frames; ++i) {
            const double t = static_cast<double>(i) / fs;
            // Chirp sweep (200 Hz -> 4200 Hz) + harmonic chord, all within [0..3072) bins.
            const double chirp_phase = kTwoPi * (200.0 * t + 320.0 * t * t);
            const double chord =
                0.25 * std::sin(kTwoPi * 261.63 * t) +
                0.20 * std::sin(kTwoPi * 329.63 * t + 0.5) +
                0.20 * std::cos(kTwoPi * 392.00 * t);
            input_lr[2u * i] = static_cast<float>(0.35 * std::sin(chirp_phase) + chord);
            input_lr[2u * i + 1u] = static_cast<float>(0.35 * std::cos(chirp_phase) - 0.8 * chord);
        }

        std::vector<float> tensor(spec.tensor_elements(), 0.0f);
        std::vector<float> recon_lr(frames * 2u, 0.0f);

        stft.forward(input_lr.data(), frames, tensor.data());
        stft.inverse(tensor.data(), recon_lr.data(), frames, 0u);

        double sum_sq_err = 0.0;
        for (std::size_t i = 0u; i < input_lr.size(); ++i) {
            const double d = static_cast<double>(recon_lr[i] - input_lr[i]);
            sum_sq_err += d * d;
        }
        const double rms_err = std::sqrt(sum_sq_err / static_cast<double>(input_lr.size()));
        BETTERAM_CHECK(rms_err < 1e-3);
    }
}

// ============================================================================
// Test 3: StereoResampler 48k -> 44.1k -> 48k Accuracy & Zero-Copy Bypass
// ============================================================================

BETTERAM_TEST(stereo_resampler_48k_44k1_48k_accuracy_and_bypass) {
    // 3a. Equal-rate bypass check.
    {
        StereoResampler bypass(44100u, 44100u);
        BETTERAM_CHECK(bypass.is_bypass());
        std::vector<float> in{0.1f, -0.2f, 0.3f, -0.4f, 0.5f, -0.6f};
        std::vector<float> out;
        const std::size_t n = bypass.process(in.data(), 3u, out);
        BETTERAM_CHECK_EQ(n, 3u);
        BETTERAM_CHECK_EQ(out.size(), in.size());
        for (std::size_t i = 0u; i < in.size(); ++i) {
            BETTERAM_CHECK_EQ(out[i], in[i]);
        }
    }

    // 3b. Stateless zero-phase block round-trip: 48000 -> 44100 -> 48000.
    constexpr std::uint32_t kHostRate = 48000u;
    constexpr std::uint32_t kModelRate = 44100u;
    constexpr std::size_t kFrames = 48000u; // 1.0 s
    std::vector<float> orig_lr(kFrames * 2u, 0.0f);
    for (std::size_t i = 0u; i < kFrames; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(kHostRate);
        orig_lr[2u * i] = static_cast<float>(0.70 * std::sin(kTwoPi * 1000.0 * t));
        orig_lr[2u * i + 1u] = static_cast<float>(0.55 * std::cos(kTwoPi * 2400.0 * t));
    }

    std::vector<float> mid_44k;
    std::vector<float> back_48k;
    const std::size_t n44 =
        StereoResampler::resample_block(orig_lr.data(), kFrames, kHostRate, kModelRate, mid_44k);
    const std::size_t n48 =
        StereoResampler::resample_block(mid_44k.data(), n44, kModelRate, kHostRate, back_48k);
    BETTERAM_CHECK_EQ(n48, kFrames);

    // Measure interior region (away from boundary clamp).
    constexpr std::size_t kMargin = 256u;
    double err_sq = 0.0;
    std::size_t count = 0u;
    for (std::size_t i = kMargin; i < kFrames - kMargin; ++i) {
        const double dl = static_cast<double>(back_48k[2u * i] - orig_lr[2u * i]);
        const double dr = static_cast<double>(back_48k[2u * i + 1u] - orig_lr[2u * i + 1u]);
        err_sq += dl * dl + dr * dr;
        count += 2u;
    }
    const double block_rms_err = std::sqrt(err_sq / static_cast<double>(count));
    BETTERAM_CHECK(block_rms_err < 1e-3);

    // 3c. Streaming chunked round-trip: 48000 -> 44100 -> 48000 in 512-frame chunks.
    StereoResampler down(kHostRate, kModelRate);
    StereoResampler up(kModelRate, kHostRate);
    std::vector<float> streamed_48k;
    streamed_48k.reserve(kFrames * 2u);
    std::vector<float> tmp44;
    std::vector<float> tmp48;
    std::size_t off = 0u;
    while (off < kFrames) {
        const std::size_t n = std::min<std::size_t>(512u, kFrames - off);
        const std::size_t m = down.process(orig_lr.data() + off * 2u, n, tmp44);
        if (m > 0u) {
            const std::size_t k = up.process(tmp44.data(), m, tmp48);
            streamed_48k.insert(
                streamed_48k.end(),
                tmp48.begin(),
                tmp48.begin() + static_cast<std::ptrdiff_t>(k * 2u));
        }
        off += n;
    }

    const std::size_t streamed_frames = streamed_48k.size() / 2u;
    BETTERAM_CHECK(streamed_frames > kFrames - 512u);
    const std::size_t start_meas = 4800u;
    const std::size_t len_meas = 24000u;
    const double amp_l = single_freq_amplitude(streamed_48k.data(), start_meas, len_meas, 0u, 1000.0, 48000.0);
    const double amp_r = single_freq_amplitude(streamed_48k.data(), start_meas, len_meas, 1u, 2400.0, 48000.0);
    BETTERAM_CHECK_NEAR(amp_l, 0.70, 0.01);
    BETTERAM_CHECK_NEAR(amp_r, 0.55, 0.01);
}

// ============================================================================
// Test 4: KaraokePitchShifter Transposes 440 Hz Accurately With Zero Drift
// ============================================================================

BETTERAM_TEST(karaoke_pitch_shifter_transposes_440hz_with_zero_tempo_drift) {
    constexpr std::uint32_t kFs = 48000u;
    constexpr std::size_t kTotalFrames = 72000u; // 1.5 s

    std::vector<float> orig(kTotalFrames * 2u, 0.0f);
    for (std::size_t i = 0u; i < kTotalFrames; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(kFs);
        const float s = static_cast<float>(0.6 * std::sin(kTwoPi * 440.0 * t));
        orig[2u * i] = s;
        orig[2u * i + 1u] = s;
    }

    // 4a. Zero semitones must be 100% bit-exact zero-copy bypass.
    {
        KaraokePitchShifter shifter;
        std::vector<float> buf = orig;
        shifter.process_stereo_f32(buf.data(), kTotalFrames, kFs, 0);
        BETTERAM_CHECK(shifter.is_bypassed());
        for (std::size_t i = 0u; i < buf.size(); ++i) {
            BETTERAM_CHECK_EQ(buf[i], orig[i]);
        }
    }

    // 4b. Verify +5 semitones (587.33 Hz) and +12 semitones (880.0 Hz) with identical duration.
    const int test_shifts[2] = {5, 12};
    for (const int semi : test_shifts) {
        KaraokePitchShifter shifter;
        shifter.prepare(kFs);
        std::vector<float> buf = orig;

        std::size_t done = 0u;
        while (done < kTotalFrames) {
            const std::size_t chunk = std::min<std::size_t>(512u, kTotalFrames - done);
            shifter.process_stereo_f32(buf.data() + done * 2u, chunk, kFs, semi);
            done += chunk;
        }
        BETTERAM_CHECK_EQ(buf.size(), orig.size());

        const double target_hz = 440.0 * std::pow(2.0, static_cast<double>(semi) / 12.0);
        const std::size_t meas_start = 24000u; // 0.5 s settle
        const std::size_t meas_len = 24000u;   // 0.5 s window

        const double amp_target =
            single_freq_amplitude(buf.data(), meas_start, meas_len, 0u, target_hz, static_cast<double>(kFs));
        const double amp_orig =
            single_freq_amplitude(buf.data(), meas_start, meas_len, 0u, 440.0, static_cast<double>(kFs));

        // Search around target frequency to verify peak alignment within +-8 Hz.
        double best_freq = target_hz;
        double best_amp = 0.0;
        for (double f = target_hz - 20.0; f <= target_hz + 20.0; f += 1.0) {
            const double a =
                single_freq_amplitude(buf.data(), meas_start, meas_len, 0u, f, static_cast<double>(kFs));
            if (a > best_amp) {
                best_amp = a;
                best_freq = f;
            }
        }

        BETTERAM_CHECK(std::abs(best_freq - target_hz) <= 8.0);
        BETTERAM_CHECK(amp_target > 0.30);
        BETTERAM_CHECK(ratio_to_db(amp_target, amp_orig) >= 15.0);

        // Toggle back to 0 semitones and ensure smooth return to zero-copy bypass.
        std::vector<float> tail(4800u * 2u, 0.0f);
        shifter.process_stereo_f32(tail.data(), 4800u, kFs, 0);
        BETTERAM_CHECK(shifter.is_bypassed());
        for (const float v : tail) {
            BETTERAM_CHECK(std::isfinite(v));
        }
    }
}

// ============================================================================
// Test 5: NeuralSingStream Lock-Free Streaming (Karaoke >= 20 dB & AI Acapella >= 20 dB)
// ============================================================================

BETTERAM_TEST(neural_sing_stream_mock_model_karaoke_and_acapella) {
    constexpr std::uint32_t kFs = 44100u;
    constexpr double kVocalHz = 440.0;
    constexpr double kInstHz = 1800.0;
    constexpr double kToneAmp = 0.35;

    auto make_mix_block = [](std::size_t start_frame, std::size_t num_frames) {
        std::vector<float> buf(num_frames * 2u, 0.0f);
        for (std::size_t i = 0u; i < num_frames; ++i) {
            const double t = static_cast<double>(start_frame + i) / static_cast<double>(kFs);
            const double voc = kToneAmp * std::sin(kTwoPi * kVocalHz * t);
            const double inst = kToneAmp * std::sin(kTwoPi * kInstHz * t);
            buf[2u * i] = static_cast<float>(voc + inst);
            buf[2u * i + 1u] = static_cast<float>(voc - inst);
        }
        return buf;
    };

    auto verify_mode = [&](SingEngineMode mode, const NeuralSingModelSpec& spec) {
        // Compute vocal frequency bin range for this FFT size (440 Hz -> bin ~76.6 for 7680, ~61.3 for 6144).
        const double voc_bin = kVocalHz * static_cast<double>(spec.fft_size) / static_cast<double>(kFs);
        const std::uint32_t lo = static_cast<std::uint32_t>(std::max(5.0, std::floor(voc_bin - 25.0)));
        const std::uint32_t hi = static_cast<std::uint32_t>(std::ceil(voc_bin + 25.0));

        NeuralSingStream stream;
        stream.prepare(kFs);
        stream.set_model(std::make_shared<MockBandVocalModel>(spec, lo, hi));

        NeuralSingParams karaoke_params{};
        karaoke_params.enabled = true;
        karaoke_params.mode = mode;
        karaoke_params.vocal_gain = 0.0f;
        karaoke_params.inst_gain = 1.0f;
        karaoke_params.pitch_semitones = 0;

        std::size_t frame_cursor = 0u;
        auto push_and_process = [&](std::size_t total_frames, const NeuralSingParams& p) {
            std::vector<float> out = make_mix_block(frame_cursor, total_frames);
            std::size_t done = 0u;
            while (done < total_frames) {
                const std::size_t n = std::min<std::size_t>(512u, total_frames - done);
                stream.process_stereo_f32(out.data() + done * 2u, n, kFs, p);
                done += n;
            }
            frame_cursor += total_frames;
            return out;
        };

        // Prime hop 0 (16384 >= 11025 + 4096 = 15121) + hop 1 (11264 >= 11025) so out_ring holds
        // 22050 frames >= 420 ms jitter cushion (18522 frames @ 44.1 kHz) with zero underruns.
        (void)push_and_process(16384u, karaoke_params);
        BETTERAM_CHECK(stream.wait_for_windows(1u, 10000u));

        (void)push_and_process(11264u, karaoke_params);
        BETTERAM_CHECK(stream.wait_for_windows(2u, 10000u));

        // Feed hop 2 (11264 frames <= 22050 buffered) to complete the 60 ms cosine crossfade into 100% pure neural stems.
        (void)push_and_process(11264u, karaoke_params);
        BETTERAM_CHECK(stream.wait_for_windows(3u, 10000u));

        // Capture steady-state Pure Karaoke output (vocal_gain=0, inst_gain=1).
        const std::vector<float> karaoke_out = push_and_process(11264u, karaoke_params);
        BETTERAM_CHECK(stream.wait_for_windows(4u, 10000u));

        const NeuralSingTelemetry tel = stream.telemetry();
        BETTERAM_CHECK(tel.model_loaded);
        BETTERAM_CHECK(tel.neural_active);
        BETTERAM_CHECK(tel.windows_processed >= 4u);
        BETTERAM_CHECK(tel.underrun_count == 0u);

        const double k_voc_amp = single_freq_amplitude(
            karaoke_out.data(), 1024u, 8192u, 0u, kVocalHz, static_cast<double>(kFs));
        const double k_inst_amp = single_freq_amplitude(
            karaoke_out.data(), 1024u, 8192u, 0u, kInstHz, static_cast<double>(kFs));

        const double voc_cancel_db = ratio_to_db(kToneAmp, k_voc_amp);
        const double inst_keep_db = ratio_to_db(k_inst_amp, kToneAmp);
        BETTERAM_CHECK(voc_cancel_db >= 20.0);
        BETTERAM_CHECK(std::abs(inst_keep_db) <= 1.5);

        // Switch instantaneously to AI Acapella (vocal_gain=1, inst_gain=0).
        NeuralSingParams acapella_params = karaoke_params;
        acapella_params.vocal_gain = 1.0f;
        acapella_params.inst_gain = 0.0f;

        // Settle 15 ms gain ramp + capture steady-state AI Acapella output.
        const std::uint64_t w_aca = stream.telemetry().windows_processed;
        (void)push_and_process(4096u, acapella_params);
        const std::vector<float> acapella_out = push_and_process(11264u, acapella_params);
        BETTERAM_CHECK(stream.wait_for_windows(w_aca + 1u, 10000u));

        const double a_voc_amp = single_freq_amplitude(
            acapella_out.data(), 1024u, 8192u, 0u, kVocalHz, static_cast<double>(kFs));
        const double a_inst_amp = single_freq_amplitude(
            acapella_out.data(), 1024u, 8192u, 0u, kInstHz, static_cast<double>(kFs));

        const double inst_cancel_db = ratio_to_db(kToneAmp, a_inst_amp);
        const double voc_keep_db = ratio_to_db(a_voc_amp, kToneAmp);
        BETTERAM_CHECK(inst_cancel_db >= 20.0);
        BETTERAM_CHECK(std::abs(voc_keep_db) <= 1.5);

        // Verify Vocal-Pause Instrumental Break Suppression in AI Acapella:
        // Feed beat-only audio (NO vocal, only kInstHz instrumental!) -> Adaptive VIR Vocal Gate + Wiener
        // must crush beat bleed by >= 26 dB during the vocal pause!
        auto push_beat_only = [&](std::size_t total_frames) {
            std::vector<float> out(total_frames * 2u, 0.0f);
            for (std::size_t i = 0u; i < total_frames; ++i) {
                const double t = static_cast<double>(frame_cursor + i) / static_cast<double>(kFs);
                const double inst = kToneAmp * std::sin(kTwoPi * kInstHz * t);
                out[2u * i] = static_cast<float>(inst);
                out[2u * i + 1u] = static_cast<float>(-inst);
            }
            std::size_t done = 0u;
            while (done < total_frames) {
                const std::size_t n = std::min<std::size_t>(512u, total_frames - done);
                stream.process_stereo_f32(out.data() + done * 2u, n, kFs, acapella_params);
                done += n;
            }
            frame_cursor += total_frames;
            return out;
        };
        const std::uint64_t w_before = stream.telemetry().windows_processed;
        (void)push_beat_only(11264u);
        BETTERAM_CHECK(stream.wait_for_windows(w_before + 1u, 10000u));
        (void)push_beat_only(11264u);
        BETTERAM_CHECK(stream.wait_for_windows(w_before + 2u, 10000u));
        const std::vector<float> pause_out = push_beat_only(11264u);
        const double pause_inst_amp = single_freq_amplitude(
            pause_out.data(), 2048u, 8192u, 0u, kInstHz, static_cast<double>(kFs));
        const double pause_reject_db = ratio_to_db(kToneAmp, pause_inst_amp);
        BETTERAM_CHECK(pause_reject_db >= 26.0);
        BETTERAM_CHECK(stream.telemetry().underrun_count == 0u);
    };

    verify_mode(SingEngineMode::NeuralVocFt, kVocFtSpec);
    verify_mode(SingEngineMode::NeuralInstHq, kInstHqSpec);
}

// ============================================================================
// Test 6: Conditional Live DirectML GPU Smoke Test (UVR-MDX-NET-Voc_FT.onnx)
// ============================================================================

BETTERAM_TEST(live_directml_gpu_smoke_test_if_staged) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path models_dir = OnnxDirectMlVocalModel::default_models_dir();
    const fs::path dll_path = models_dir / "onnxruntime.dll";
    const fs::path model_path = models_dir / kVocFtSpec.filename;

    if (!fs::is_regular_file(dll_path, ec) || !fs::is_regular_file(model_path, ec)) {
        std::cout << "[SKIP] Live DirectML GPU smoke test (stage onnxruntime.dll + "
                  << kVocFtSpec.filename << " in " << models_dir.string() << ")\n";
        return;
    }

    OnnxDirectMlVocalModel model;
    std::string err;
    const bool loaded = model.load(model_path, kVocFtSpec, models_dir, &err);
    if (!loaded) {
        std::cerr << "Model load error: " << err << "\n";
    }
    BETTERAM_CHECK(loaded);
    BETTERAM_CHECK(model.is_loaded());

    // Prepare real [1, 4, 3072, 256] STFT tensor from a stereo harmonic chord.
    MdxStft stft(kVocFtSpec);
    const std::size_t chunk = kVocFtSpec.chunk_samples();
    std::vector<float> audio_lr(chunk * 2u, 0.0f);
    for (std::size_t i = 0u; i < chunk; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(kVocFtSpec.model_rate);
        const float voc = static_cast<float>(0.3 * std::sin(kTwoPi * 440.0 * t));
        const float inst = static_cast<float>(0.3 * std::sin(kTwoPi * 220.0 * t));
        audio_lr[2u * i] = voc + inst;
        audio_lr[2u * i + 1u] = voc - inst;
    }

    std::vector<float> in_spec(kVocFtSpec.tensor_elements(), 0.0f);
    std::vector<float> out_spec(kVocFtSpec.tensor_elements(), 0.0f);
    stft.forward(audio_lr.data(), chunk, in_spec.data());

    const auto t0 = std::chrono::steady_clock::now();
    const bool ok = model.run(in_spec.data(), out_spec.data());
    const auto t1 = std::chrono::steady_clock::now();
    const double cold_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

    const auto t2 = std::chrono::steady_clock::now();
    const bool ok_warm = model.run(in_spec.data(), out_spec.data());
    const auto t3 = std::chrono::steady_clock::now();
    const double warm_ms = std::chrono::duration<double, std::milli>(t3 - t2).count();

    std::cout << "[INFO] " << model.provider_name()
              << " cold_inference_ms = " << cold_ms
              << " ms, warm_inference_ms = " << warm_ms << " ms\n";

    BETTERAM_CHECK(ok);
    BETTERAM_CHECK(ok_warm);
    double max_abs = 0.0;
    for (const float v : out_spec) {
        BETTERAM_CHECK(std::isfinite(v));
        max_abs = std::max(max_abs, std::abs(static_cast<double>(v)));
    }
    BETTERAM_CHECK(max_abs > 1e-6);
}

int main() {
    return betteram::test::run_all("betteram_test_neural_sing_engine");
}
