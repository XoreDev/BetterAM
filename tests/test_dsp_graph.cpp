#include "betteram/core/dsp_graph.hpp"
#include "test_framework.hpp"

#ifdef _WIN32
#include "win/audio_device_watch.hpp"
#endif

#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <new>
#include <numbers>
#include <vector>

using namespace betteram::core;

namespace {

thread_local bool g_trap_allocations = false;
thread_local std::uint64_t g_trapped_alloc_count = 0;

} // namespace

// Global operator new override in this test executable to PROVE 0 allocations on the real-time audio thread!
void* operator new(std::size_t size) {
    if (g_trap_allocations) {
        g_trapped_alloc_count += 1;
    }
    void* p = std::malloc(size == 0 ? 1 : size);
    if (!p) throw std::bad_alloc();
    return p;
}

void operator delete(void* p) noexcept {
    std::free(p);
}

void operator delete(void* p, std::size_t) noexcept {
    std::free(p);
}

namespace {

double measure_steady_rms_db(RealTimeDspGraph& dsp, double freq_hz, double fs) {
    constexpr std::size_t kFrames = 512;
    std::vector<float> buf(kFrames * 2);
    double phase = 0.0;
    const double dphase = 2.0 * std::numbers::pi_v<double> * freq_hz / fs;

    // Warm up filter transients (12 blocks)
    for (int blk = 0; blk < 12; ++blk) {
        for (std::size_t i = 0; i < kFrames; ++i) {
            const float s = static_cast<float>(0.25 * std::sin(phase));
            buf[2 * i] = s;
            buf[2 * i + 1] = s;
            phase += dphase;
        }
        dsp.process_interleaved_stereo(buf.data(), kFrames);
    }

    // Measure steady-state RMS over 4 blocks
    double sum_sq = 0.0;
    std::size_t total = 0;
    for (int blk = 0; blk < 4; ++blk) {
        for (std::size_t i = 0; i < kFrames; ++i) {
            const float s = static_cast<float>(0.25 * std::sin(phase));
            buf[2 * i] = s;
            buf[2 * i + 1] = s;
            phase += dphase;
        }
        dsp.process_interleaved_stereo(buf.data(), kFrames);
        for (std::size_t i = 0; i < kFrames; ++i) {
            sum_sq += double(buf[2 * i]) * double(buf[2 * i]);
            ++total;
        }
    }
    const double rms = std::sqrt(sum_sq / static_cast<double>(total));
    const double ref_rms = 0.25 / std::sqrt(2.0);
    return 20.0 * std::log10(rms / ref_rms);
}

} // namespace

BETTERAM_TEST(audio_callback_proves_zero_heap_allocations_across_256_buffers) {
    RealTimeDspGraph dsp;
    dsp.prepare(48000.0);

    const auto hd600 = match_profile_for_device_name("Headphones (Sennheiser HD 600 DAC)");
    BETTERAM_CHECK(hd600.has_value());
    DspProfile active = *hd600;
    active.iso226_loudness_enabled = true;
    active.volume_attenuation_db = -18.0;
    active.atmos_leveler_enabled = true;
    active.atmos_gain_db = compute_atmos_match_gain_db(-21.0, -14.0);
    dsp.stage_profile(active);

    std::vector<float> buffer(512 * 2, 0.15f);

    g_trapped_alloc_count = 0;
    g_trap_allocations = true;
    for (int b = 0; b < 256; ++b) {
        for (std::size_t i = 0; i < 512; ++i) {
            const float s = static_cast<float>(0.35 * std::sin(0.05 * double(b * 512 + i)));
            buffer[2 * i] = s;
            buffer[2 * i + 1] = s * 0.9f;
        }
        dsp.process_interleaved_stereo(buffer.data(), 512);
    }
    g_trap_allocations = false;

    BETTERAM_CHECK_EQ(g_trapped_alloc_count, 0ULL);

    AudioTelemetryFrame frame{};
    BETTERAM_CHECK(dsp.pop_telemetry(frame));
    BETTERAM_CHECK(std::isfinite(frame.momentary_lufs));
    BETTERAM_CHECK(frame.phase_correlation > 0.9f);
}

BETTERAM_TEST(parametric_eq_frequency_response_accuracy_within_0_15_db) {
    RealTimeDspGraph dsp;
    dsp.prepare(48000.0);

    DspProfile eq{};
    eq.id = "test-1k-boost";
    eq.name = "1kHz +6dB Peak";
    eq.eq_enabled = true;
    eq.true_peak_limiter_enabled = false;
    eq.bands[0] = EqBandSpec{BiquadType::Peaking, 1000.0, 2.0, +6.0};
    dsp.stage_profile(eq);

    const double gain_100 = measure_steady_rms_db(dsp, 100.0, 48000.0);
    const double gain_1k = measure_steady_rms_db(dsp, 1000.0, 48000.0);
    const double gain_8k = measure_steady_rms_db(dsp, 8000.0, 48000.0);

    BETTERAM_CHECK_NEAR(gain_1k, +6.0, 0.15);
    BETTERAM_CHECK(std::abs(gain_100) < 0.25);
    BETTERAM_CHECK(std::abs(gain_8k) < 0.25);
}

BETTERAM_TEST(true_peak_limiter_enforces_ceiling_and_rejects_nan) {
    RealTimeDspGraph dsp;
    dsp.prepare(48000.0);

    DspProfile hot{};
    hot.preamp_db = +12.0;
    hot.true_peak_limiter_enabled = true;
    hot.ceiling_dbtp = -0.3;
    dsp.stage_profile(hot);

    std::vector<float> buf(1024 * 2);
    for (std::size_t i = 0; i < 1024; ++i) {
        buf[2 * i] = static_cast<float>(0.95 * std::sin(0.21 * double(i)));
        buf[2 * i + 1] = static_cast<float>(0.95 * std::cos(0.21 * double(i)));
    }
    buf[10] = std::numeric_limits<float>::quiet_NaN(); // hostile NaN input

    dsp.process_interleaved_stereo(buf.data(), 1024);

    const float ceiling_lin = static_cast<float>(std::pow(10.0, -0.3 / 20.0)) + 1e-4f;
    for (const float sample : buf) {
        BETTERAM_CHECK(std::isfinite(sample));
        BETTERAM_CHECK(std::abs(sample) <= ceiling_lin);
    }
}

BETTERAM_TEST(signal_path_xray_flags_hires_resampling_and_device_autoeq_switching) {
    const auto xm5 = match_profile_for_device_name("Headphones (WH-1000XM5 Stereo)");
    const auto monitors = match_profile_for_device_name("Speakers (Studio Monitor Interface)");
    BETTERAM_CHECK(xm5.has_value() && xm5->crossfeed_enabled);
    BETTERAM_CHECK(monitors.has_value() && !monitors->crossfeed_enabled);

    const StreamFormatInfo hires_src{"ALAC Hi-Res Lossless", 192000, 24, 2, false};
    const StreamFormatInfo win_48k{"WASAPI Shared PCM", 48000, 32, 2, false};
    const SignalPathReport warn = build_signal_path_report(hires_src, win_48k, "WH-1000XM5", *xm5, -13.5);
    BETTERAM_CHECK_EQ(warn.health, SignalPathHealth::ResamplingWarning);

    const StreamFormatInfo cd_src{"ALAC Lossless", 44100, 16, 2, false};
    const SignalPathReport clean = build_signal_path_report(cd_src, win_48k, "Studio Monitors", *monitors, -14.1);
    BETTERAM_CHECK_EQ(clean.health, SignalPathHealth::Clean);

    const StreamFormatInfo unknown_src{"Unknown", 0, 0, 2, false};
    const SignalPathReport unk = build_signal_path_report(unknown_src, win_48k, "Studio Monitors", *monitors, -70.0);
    BETTERAM_CHECK_EQ(unk.health, SignalPathHealth::Unknown);

#ifdef _WIN32
    // Read-only query against real Windows WASAPI endpoint on this host (gracefully handles headless VMs).
    std::string err;
    const auto ep = betteram::win::query_default_audio_endpoint(&err);
    if (ep) {
        BETTERAM_CHECK(ep->mix_format.sample_rate_hz >= 8000);
    }
#endif
}

BETTERAM_TEST(transparent_profile_is_bit_exact_and_192khz_rate_switch_recompiles_eq_zero_alloc) {
    // 1. Studio Monitors (Transparent) MUST be 100% bit-exact pass-through even on hot +/-0.995 peaks @ 192 kHz!
    const auto monitors = match_profile_for_device_name("Speakers (Studio Monitor)");
    BETTERAM_CHECK(monitors.has_value());
    BETTERAM_CHECK(!monitors->eq_enabled);
    BETTERAM_CHECK(!monitors->crossfeed_enabled);
    BETTERAM_CHECK(!monitors->true_peak_limiter_enabled);

    RealTimeDspGraph dsp;
    dsp.prepare(192000.0);
    dsp.stage_profile(*monitors);

    constexpr std::size_t kFrames = 1920; // 10 ms @ 192 kHz
    std::vector<float> orig(kFrames * 2u);
    for (std::size_t i = 0; i < kFrames; ++i) {
        orig[2u * i] = static_cast<float>(0.995 * std::sin(0.03 * static_cast<double>(i)));
        orig[2u * i + 1u] = static_cast<float>(0.995 * std::cos(0.05 * static_cast<double>(i)));
    }
    std::vector<float> buf = orig;

    g_trapped_alloc_count = 0;
    g_trap_allocations = true;
    dsp.process_interleaved_stereo(buf.data(), kFrames);
    g_trap_allocations = false;

    BETTERAM_CHECK_EQ(g_trapped_alloc_count, 0ULL);
    BETTERAM_CHECK_EQ(std::memcmp(buf.data(), orig.data(), buf.size() * sizeof(float)), 0);

    // 2. Switching 48 kHz <-> 192 kHz MUST recompile EQ coefficients with 0 heap allocations and exact +6 dB @ 1 kHz!
    RealTimeDspGraph eq_dsp;
    eq_dsp.prepare(48000.0);
    DspProfile eq{};
    eq.id = "test-1k-192";
    eq.name = "1kHz +6dB Peak";
    eq.eq_enabled = true;
    eq.true_peak_limiter_enabled = false;
    eq.bands[0] = EqBandSpec{BiquadType::Peaking, 1000.0, 2.0, +6.0};
    eq_dsp.stage_profile(eq);

    // Process one block at 48 kHz so current_params_ is loaded at 48 kHz
    std::vector<float> warmup(512 * 2, 0.0f);
    eq_dsp.process_interleaved_stereo(warmup.data(), 512);

    // Switch sample rate to 192 kHz WITHOUT re-staging profile (simulating live WASAPI stream rate switch!)
    g_trapped_alloc_count = 0;
    g_trap_allocations = true;
    eq_dsp.prepare(192000.0);
    g_trap_allocations = false;
    BETTERAM_CHECK_EQ(g_trapped_alloc_count, 0ULL);

    // Verify 1 kHz peaking filter was recompiled accurately for 192 kHz (if stale 48 kHz coeffs remained,
    // peak would have shifted to 4 kHz and 1 kHz gain would be ~0 dB instead of +6 dB!).
    const double gain_1k_192 = measure_steady_rms_db(eq_dsp, 1000.0, 192000.0);
    const double gain_4k_192 = measure_steady_rms_db(eq_dsp, 4000.0, 192000.0);
    BETTERAM_CHECK_NEAR(gain_1k_192, +6.0, 0.20);
    BETTERAM_CHECK(std::abs(gain_4k_192) < 0.35);
}

int main() {
    return betteram::test::run_all("betteram_test_dsp_graph");
}
