#include "win/karaoke_mic_studio.hpp"
#include "win/sing_model_manager.hpp"
#include "test_framework.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <numbers>
#include <string>
#include <vector>

using namespace betteram::win;

namespace {

[[nodiscard]] std::vector<float> make_harmonic_vocal_wave(
    double fundamental_hz,
    std::uint32_t sample_rate_hz,
    std::size_t num_samples,
    float amplitude = 0.45f) {
    std::vector<float> out(num_samples, 0.0f);
    const double two_pi = 2.0 * std::numbers::pi_v<double>;
    const double fs = static_cast<double>(sample_rate_hz);
    for (std::size_t i = 0; i < num_samples; ++i) {
        const double t = static_cast<double>(i) / fs;
        // Rich vocal-like harmonic series (fundamental + 2nd, 3rd, 4th harmonics)
        const double val =
            1.00 * std::sin(two_pi * fundamental_hz * t) +
            0.45 * std::sin(two_pi * 2.0 * fundamental_hz * t + 0.3) +
            0.25 * std::sin(two_pi * 3.0 * fundamental_hz * t + 0.7) +
            0.12 * std::sin(two_pi * 4.0 * fundamental_hz * t + 1.1);
        out[i] = static_cast<float>(val * (static_cast<double>(amplitude) / 1.82));
    }
    return out;
}

[[nodiscard]] std::vector<float> make_sine_wave(
    double freq_hz,
    std::uint32_t sample_rate_hz,
    std::size_t num_samples,
    float amplitude) {
    std::vector<float> out(num_samples, 0.0f);
    const double two_pi = 2.0 * std::numbers::pi_v<double>;
    const double fs = static_cast<double>(sample_rate_hz);
    for (std::size_t i = 0; i < num_samples; ++i) {
        out[i] = amplitude * static_cast<float>(std::sin(two_pi * freq_hz * static_cast<double>(i) / fs));
    }
    return out;
}

[[nodiscard]] double compute_stereo_rms(const std::vector<float>& stereo, std::size_t start_frame, std::size_t end_frame) {
    if (end_frame <= start_frame || end_frame * 2U > stereo.size()) {
        return 0.0;
    }
    double sum_sq = 0.0;
    const std::size_t frames = end_frame - start_frame;
    for (std::size_t f = start_frame; f < end_frame; ++f) {
        const double l = static_cast<double>(stereo[f * 2U + 0U]);
        const double r = static_cast<double>(stereo[f * 2U + 1U]);
        sum_sq += 0.5 * (l * l + r * r);
    }
    return std::sqrt(sum_sq / static_cast<double>(frames));
}

[[nodiscard]] double hz_error_in_cents(double detected_hz, double expected_hz) {
    if (detected_hz <= 0.0 || expected_hz <= 0.0) {
        return 1e9;
    }
    return std::abs(1200.0 * std::log2(detected_hz / expected_hz));
}

} // namespace

BETTERAM_TEST(hz_to_note_name_and_packing) {
    float cents = 99.0f;
    BETTERAM_CHECK_EQ(hz_to_note_name(440.0f, &cents), "A4");
    BETTERAM_CHECK_NEAR(cents, 0.0f, 0.05);

    BETTERAM_CHECK_EQ(hz_to_note_name(261.6256f, &cents), "C4");
    BETTERAM_CHECK_NEAR(cents, 0.0f, 0.5);

    BETTERAM_CHECK_EQ(hz_to_note_name(329.6276f, &cents), "E4");
    BETTERAM_CHECK_NEAR(cents, 0.0f, 0.5);

    BETTERAM_CHECK_EQ(hz_to_note_name(184.9972f, &cents), "F#3");
    BETTERAM_CHECK_NEAR(cents, 0.0f, 0.5);

    BETTERAM_CHECK_EQ(hz_to_note_name(0.0f, &cents), "--");
    BETTERAM_CHECK_NEAR(cents, 0.0f, 1e-6);

    BETTERAM_CHECK_EQ(hz_to_note_name(-50.0f, &cents), "--");
    BETTERAM_CHECK_EQ(hz_to_note_name(std::numeric_limits<float>::quiet_NaN(), &cents), "--");

    BETTERAM_CHECK_EQ(pack_note_name_u32("--"), 0x00002D2DU);
    BETTERAM_CHECK_EQ(pack_note_name_u32(""), 0x00002D2DU);
    BETTERAM_CHECK_EQ(pack_note_name_u32("A4"), 0x00003441U);
}

BETTERAM_TEST(yin_pitch_detector_accuracy_and_silence) {
    constexpr std::uint32_t kFs48 = 48000U;
    constexpr std::uint32_t kFs44 = 44100U;
    constexpr std::size_t kWindow = 4096U;

    // 1. 440.0 Hz (A4) pure sine
    {
        const auto a4_sine = make_sine_wave(440.0, kFs48, kWindow, 0.5f);
        const VocalPitchReading r = detect_vocal_pitch_yin(a4_sine.data(), a4_sine.size(), kFs48);
        BETTERAM_CHECK(r.active);
        BETTERAM_CHECK_EQ(r.note_name, "A4");
        BETTERAM_CHECK(hz_error_in_cents(r.frequency_hz, 440.0) < 5.0);
        BETTERAM_CHECK(std::abs(r.cents_offset) < 5.0f);
        BETTERAM_CHECK(r.confidence > 0.90f);
        BETTERAM_CHECK(r.mic_level_db > -20.0f);
    }

    // 2. 440.0 Hz (A4) harmonic vocal wave
    {
        const auto a4_vox = make_harmonic_vocal_wave(440.0, kFs48, kWindow);
        const VocalPitchReading r = detect_vocal_pitch_yin(a4_vox.data(), a4_vox.size(), kFs48);
        BETTERAM_CHECK(r.active);
        BETTERAM_CHECK_EQ(r.note_name, "A4");
        BETTERAM_CHECK(hz_error_in_cents(r.frequency_hz, 440.0) < 5.0);
        BETTERAM_CHECK(std::abs(r.cents_offset) < 5.0f);
    }

    // 3. 261.63 Hz (C4) harmonic vocal wave @ 48 kHz and 44.1 kHz
    {
        const auto c4_48 = make_harmonic_vocal_wave(261.63, kFs48, kWindow);
        const VocalPitchReading r48 = detect_vocal_pitch_yin(c4_48.data(), c4_48.size(), kFs48);
        BETTERAM_CHECK(r48.active);
        BETTERAM_CHECK_EQ(r48.note_name, "C4");
        BETTERAM_CHECK(hz_error_in_cents(r48.frequency_hz, 261.63) < 5.0);
        BETTERAM_CHECK(std::abs(r48.cents_offset) < 5.0f);

        const auto c4_44 = make_harmonic_vocal_wave(261.63, kFs44, kWindow);
        const VocalPitchReading r44 = detect_vocal_pitch_yin(c4_44.data(), c4_44.size(), kFs44);
        BETTERAM_CHECK(r44.active);
        BETTERAM_CHECK_EQ(r44.note_name, "C4");
        BETTERAM_CHECK(hz_error_in_cents(r44.frequency_hz, 261.63) < 5.0);
    }

    // 4. 329.63 Hz (E4) harmonic vocal wave
    {
        const auto e4_vox = make_harmonic_vocal_wave(329.63, kFs48, kWindow);
        const VocalPitchReading r = detect_vocal_pitch_yin(e4_vox.data(), e4_vox.size(), kFs48);
        BETTERAM_CHECK(r.active);
        BETTERAM_CHECK_EQ(r.note_name, "E4");
        BETTERAM_CHECK(hz_error_in_cents(r.frequency_hz, 329.63) < 5.0);
        BETTERAM_CHECK(std::abs(r.cents_offset) < 5.0f);
    }

    // 5. Silence & ultra-quiet floor return active == false
    {
        const std::vector<float> silence(kWindow, 0.0f);
        const VocalPitchReading r = detect_vocal_pitch_yin(silence.data(), silence.size(), kFs48);
        BETTERAM_CHECK(!r.active);
        BETTERAM_CHECK_EQ(r.note_name, "--");
        BETTERAM_CHECK(r.mic_level_db <= -90.0f);

        // -70 dBFS quiet signal
        const auto quiet = make_sine_wave(440.0, kFs48, kWindow, 0.0003f);
        const VocalPitchReading rq = detect_vocal_pitch_yin(quiet.data(), quiet.size(), kFs48);
        BETTERAM_CHECK(!rq.active);
        BETTERAM_CHECK_EQ(rq.note_name, "--");
    }
}

BETTERAM_TEST(karaoke_vocal_chain_hpf_gate_reverb_and_limiter) {
    constexpr std::uint32_t kFs = 48000U;

    // 1. 85 Hz Butterworth HPF strongly attenuates 30 Hz rumble while passing 440 Hz vocal tone
    {
        KaraokeMicConfig cfg{};
        cfg.enabled = true;
        cfg.mic_gain = 1.0f;
        cfg.reverb_wet = 0.0f;
        cfg.echo_wet = 0.0f;
        cfg.gate_threshold_db = -90.0f;
        cfg.monitor_compression = false;

        constexpr std::size_t kFrames = 24000U; // 0.5 s
        const auto rumble_30hz = make_sine_wave(30.0, kFs, kFrames, 0.35f);
        const auto vocal_440hz = make_sine_wave(440.0, kFs, kFrames, 0.35f);
        std::vector<float> out_30(kFrames * 2U, 0.0f);
        std::vector<float> out_440(kFrames * 2U, 0.0f);

        KaraokeVocalChain chain;
        chain.prepare(kFs);
        chain.process_mono_to_stereo(rumble_30hz.data(), out_30.data(), kFrames, cfg);

        chain.reset();
        chain.process_mono_to_stereo(vocal_440hz.data(), out_440.data(), kFrames, cfg);

        const double rms_30 = compute_stereo_rms(out_30, kFrames / 2U, kFrames);
        const double rms_440 = compute_stereo_rms(out_440, kFrames / 2U, kFrames);
        BETTERAM_CHECK(rms_440 > 0.20);
        const double attenuation_db = 20.0 * std::log10(rms_440 / std::max(rms_30, 1e-12));
        // Theoretical 2nd-order Butterworth 85 Hz HPF attenuation at 30 Hz is ~18.1 dB
        BETTERAM_CHECK(attenuation_db > 15.0);
    }

    // 2. Noise gate silences -60 dBFS room floor (default threshold = -44 dBFS)
    {
        KaraokeMicConfig cfg{};
        cfg.enabled = true;
        cfg.mic_gain = 1.0f;
        cfg.reverb_wet = 0.0f;
        cfg.echo_wet = 0.0f;
        cfg.gate_threshold_db = -44.0f;
        cfg.monitor_compression = true;

        constexpr std::size_t kFrames = 12000U;
        const auto room_floor = make_sine_wave(500.0, kFs, kFrames, 0.001f); // -60 dBFS
        std::vector<float> out(kFrames * 2U, 0.0f);

        KaraokeVocalChain chain;
        chain.prepare(kFs);
        chain.process_mono_to_stereo(room_floor.data(), out.data(), kFrames, cfg);

        const double floor_rms = compute_stereo_rms(out, 0U, kFrames);
        BETTERAM_CHECK(floor_rms < 1e-6);

        // Also verify gate closes cleanly after a loud phrase drops back to -60 dBFS
        const auto loud_phrase = make_sine_wave(500.0, kFs, 4800U, 0.35f);
        std::vector<float> loud_out(4800U * 2U, 0.0f);
        chain.process_mono_to_stereo(loud_phrase.data(), loud_out.data(), loud_phrase.size(), cfg);
        BETTERAM_CHECK(compute_stereo_rms(loud_out, 2400U, 4800U) > 0.10);

        const auto trailing_floor = make_sine_wave(500.0, kFs, 19200U, 0.001f); // 400 ms at -60 dBFS
        std::vector<float> trailing_out(trailing_floor.size() * 2U, 0.0f);
        chain.process_mono_to_stereo(trailing_floor.data(), trailing_out.data(), trailing_floor.size(), cfg);
        const double closed_rms = compute_stereo_rms(trailing_out, 14400U, 19200U);
        BETTERAM_CHECK(closed_rms < 1e-4);
    }

    // 3. Reverb produces smooth decaying stereo tail after impulse
    {
        KaraokeMicConfig cfg{};
        cfg.enabled = true;
        cfg.mic_gain = 1.0f;
        cfg.reverb_wet = 0.70f;
        cfg.echo_wet = 0.0f;
        cfg.gate_threshold_db = -44.0f;
        cfg.monitor_compression = false;

        constexpr std::size_t kFrames = 24000U; // 0.5 s
        std::vector<float> impulse(kFrames, 0.0f);
        impulse[0] = 0.9f;
        std::vector<float> out(kFrames * 2U, 0.0f);

        KaraokeVocalChain chain;
        chain.prepare(kFs);
        chain.process_mono_to_stereo(impulse.data(), out.data(), kFrames, cfg);

        const double early_tail_rms = compute_stereo_rms(out, 1500U, 8000U);
        const double late_tail_rms = compute_stereo_rms(out, 16000U, 23500U);
        BETTERAM_CHECK(early_tail_rms > 2e-4);
        BETTERAM_CHECK(late_tail_rms > 1e-5);
        BETTERAM_CHECK(late_tail_rms < early_tail_rms);

        // Verify true stereo decorrelation (L != R in reverb tail)
        double diff_sq = 0.0;
        for (std::size_t f = 1500U; f < 10000U; ++f) {
            const double d = static_cast<double>(out[f * 2U + 0U] - out[f * 2U + 1U]);
            diff_sq += d * d;
        }
        const double stereo_diff_rms = std::sqrt(diff_sq / 8500.0);
        BETTERAM_CHECK(stereo_diff_rms > 2e-4);
    }

    // 4. Soft-clip safety limiter strictly caps peak below 1.0 even under extreme shouting/feedback
    {
        KaraokeMicConfig cfg{};
        cfg.enabled = true;
        cfg.mic_gain = 2.0f;
        cfg.reverb_wet = 1.0f;
        cfg.echo_wet = 0.6f;
        cfg.gate_threshold_db = -60.0f;
        cfg.monitor_compression = true;

        constexpr std::size_t kFrames = 16000U;
        const auto scream = make_sine_wave(1000.0, kFs, kFrames, 12.0f);
        std::vector<float> out(kFrames * 2U, 0.0f);

        KaraokeVocalChain chain;
        chain.prepare(kFs);
        chain.process_mono_to_stereo(scream.data(), out.data(), kFrames, cfg);

        float max_abs = 0.0f;
        for (const float sample : out) {
            BETTERAM_CHECK(std::isfinite(sample));
            max_abs = std::max(max_abs, std::abs(sample));
        }
        BETTERAM_CHECK(max_abs > 0.70f);
        BETTERAM_CHECK(max_abs < 1.0f);
        BETTERAM_CHECK(max_abs <= 0.90f); // -1.0 dBFS ceiling (~0.8913)
    }

    // 5. KaraokeMicStudio disabled state leaves Atmos 5.1 channels untouched
    {
        KaraokeMicStudio studio;
        BETTERAM_CHECK(!studio.is_capturing());
        BETTERAM_CHECK_EQ(studio.get_mic_status_text(), "Mic Off");
        BETTERAM_CHECK(!studio.get_pitch_reading().active);

        constexpr std::size_t kFrames = 128U;
        constexpr std::uint32_t kChannels = 6U; // 5.1 (L, R, C, LFE, Ls, Rs)
        std::vector<float> mix(kFrames * kChannels, 0.0f);
        for (std::size_t f = 0; f < kFrames; ++f) {
            mix[f * kChannels + 0U] = 0.25f;
            mix[f * kChannels + 1U] = -0.25f;
            mix[f * kChannels + 3U] = 0.75f; // Atmos LFE
            mix[f * kChannels + 5U] = 0.125f;
        }
        const std::vector<float> before = mix;
        studio.mix_into_output_f32(mix.data(), kFrames, kChannels, kFs);
        for (std::size_t i = 0; i < mix.size(); ++i) {
            BETTERAM_CHECK_NEAR(mix[i], before[i], 1e-7);
        }
    }
}

BETTERAM_TEST(sing_model_manager_inspect_status_temp_dir) {
    const std::filesystem::path default_dir = SingModelManager::default_models_dir();
    BETTERAM_CHECK(!default_dir.empty());
    BETTERAM_CHECK_EQ(default_dir.filename().wstring(), L"models");

    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::filesystem::path temp_dir =
        std::filesystem::temp_directory_path() / ("betteram_test_sing_models_" + std::to_string(nonce));
    std::error_code ec;
    std::filesystem::remove_all(temp_dir, ec);
    std::filesystem::create_directories(temp_dir, ec);

    {
        SingModelManager mgr(temp_dir);
        BETTERAM_CHECK_EQ(mgr.models_dir(), temp_dir);

        // 1. Empty directory
        const SingModelPackStatus s_empty = mgr.inspect_status();
        BETTERAM_CHECK_EQ(s_empty.models_dir, temp_dir);
        BETTERAM_CHECK(!s_empty.onnxruntime_ready);
        BETTERAM_CHECK(!s_empty.voc_ft_ready);
        BETTERAM_CHECK(!s_empty.inst_hq_ready);
        BETTERAM_CHECK(!s_empty.downloading);
        BETTERAM_CHECK_EQ(s_empty.status_text, "Neural Models Not Installed");

        // 2. Zero-byte files are not treated as ready
        {
            std::ofstream f1(temp_dir / L"onnxruntime.dll", std::ios::binary | std::ios::trunc);
            std::ofstream f2(temp_dir / L"UVR-MDX-NET-Voc_FT.onnx", std::ios::binary | std::ios::trunc);
        }
        const SingModelPackStatus s_zero = mgr.inspect_status();
        BETTERAM_CHECK(!s_zero.onnxruntime_ready);
        BETTERAM_CHECK(!s_zero.voc_ft_ready);
        BETTERAM_CHECK(!s_zero.inst_hq_ready);

        // 3. Populated dummy onnxruntime.dll + Voc_FT model
        {
            std::ofstream f1(temp_dir / L"onnxruntime.dll", std::ios::binary | std::ios::trunc);
            f1 << "MZ_DUMMY_ORT";
            std::ofstream f2(temp_dir / L"UVR-MDX-NET-Voc_FT.onnx", std::ios::binary | std::ios::trunc);
            f2 << "ONNX_DUMMY_VOC_FT";
        }
        const SingModelPackStatus s_voc = mgr.inspect_status();
        BETTERAM_CHECK(s_voc.onnxruntime_ready);
        BETTERAM_CHECK(s_voc.voc_ft_ready);
        BETTERAM_CHECK(!s_voc.inst_hq_ready);
        BETTERAM_CHECK(!s_voc.downloading);
        BETTERAM_CHECK_EQ(s_voc.status_text, "Neural Studio Ready (Voc_FT)");

        // 4. Populated Inst_HQ_3 model too
        {
            std::ofstream f3(temp_dir / L"UVR-MDX-NET-Inst_HQ_3.onnx", std::ios::binary | std::ios::trunc);
            f3 << "ONNX_DUMMY_INST_HQ_3";
        }
        const SingModelPackStatus s_all = mgr.inspect_status();
        BETTERAM_CHECK(s_all.onnxruntime_ready);
        BETTERAM_CHECK(s_all.voc_ft_ready);
        BETTERAM_CHECK(s_all.inst_hq_ready);
        BETTERAM_CHECK(!s_all.downloading);
        BETTERAM_CHECK_EQ(s_all.status_text, "Neural Studio Ready (Voc_FT + Inst_HQ_3)");

        // 5. Calling start_download_async when all requested files exist succeeds immediately (zero network I/O)
        BETTERAM_CHECK(mgr.start_download_async(true));
        const SingModelPackStatus s_noop = mgr.inspect_status();
        BETTERAM_CHECK(!s_noop.downloading);
        BETTERAM_CHECK_NEAR(s_noop.download_progress, 1.0f, 1e-6);
        mgr.cancel_download();
        mgr.stop();
    }

    std::filesystem::remove_all(temp_dir, ec);
}

int main() {
    return betteram::test::run_all("betteram_test_karaoke_mic_and_models");
}
