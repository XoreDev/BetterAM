#include "betteram/core/dsp_graph.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <numbers>

namespace betteram::core {

namespace {

constexpr double kPi = std::numbers::pi_v<double>;

[[nodiscard]] double db_to_linear(double db) noexcept {
    return std::pow(10.0, db / 20.0);
}

[[nodiscard]] double flush_denormal(double x) noexcept {
    return (std::abs(x) < 1e-24) ? 0.0 : x;
}

[[nodiscard]] std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

// 4-point Catmull-Rom / cubic Hermite interpolation for 4x oversampled true-peak estimation.
[[nodiscard]] double cubic_hermite(double y0, double y1, double y2, double y3, double t) noexcept {
    const double c0 = y1;
    const double c1 = 0.5 * (y2 - y0);
    const double c2 = y0 - 2.5 * y1 + 2.0 * y2 - 0.5 * y3;
    const double c3 = 0.5 * (y3 - y0) + 1.5 * (y1 - y2);
    return ((c3 * t + c2) * t + c1) * t + c0;
}

[[nodiscard]] double estimate_true_peak_4x(const std::array<double, 4>& h) noexcept {
    double peak = std::max(std::abs(h[1]), std::abs(h[2]));
    for (int sub = 1; sub <= 3; ++sub) {
        const double t = static_cast<double>(sub) * 0.25;
        peak = std::max(peak, std::abs(cubic_hermite(h[0], h[1], h[2], h[3], t)));
    }
    return peak;
}

} // namespace

std::vector<DspProfile> builtin_autoeq_profiles() {
    std::vector<DspProfile> out;

    // 1. Sennheiser HD 600 (Harman over-ear target: sub-bass lift + upper-mid smoothness)
    {
        DspProfile p{};
        p.id = "autoeq-sennheiser-hd600";
        p.name = "Sennheiser HD 600 (Harman Target)";
        p.eq_enabled = true;
        p.preamp_db = -5.5;
        p.crossfeed_enabled = true;
        p.bands[0] = {BiquadType::LowShelf, 95.0, 0.71, +5.2};
        p.bands[1] = {BiquadType::Peaking, 210.0, 1.10, -1.4};
        p.bands[2] = {BiquadType::Peaking, 3300.0, 2.20, -2.6};
        p.bands[3] = {BiquadType::HighShelf, 10500.0, 0.71, +1.8};
        out.push_back(std::move(p));
    }

    // 2. Sony WH-1000XM5 (Tame mid-bass bloom + restore upper-mid clarity)
    {
        DspProfile p{};
        p.id = "autoeq-sony-wh1000xm5";
        p.name = "Sony WH-1000XM5 (Balanced Studio)";
        p.eq_enabled = true;
        p.preamp_db = -4.2;
        p.crossfeed_enabled = true;
        p.bands[0] = {BiquadType::Peaking, 125.0, 0.85, -4.5};
        p.bands[1] = {BiquadType::Peaking, 2400.0, 1.40, +3.8};
        p.bands[2] = {BiquadType::Peaking, 6200.0, 2.60, +2.4};
        p.bands[3] = {BiquadType::HighShelf, 11000.0, 0.71, +2.0};
        out.push_back(std::move(p));
    }

    // 3. Apple AirPods Max (Harman clarity refinement)
    {
        DspProfile p{};
        p.id = "autoeq-airpods-max";
        p.name = "Apple AirPods Max (Studio Clarity)";
        p.eq_enabled = true;
        p.preamp_db = -3.8;
        p.crossfeed_enabled = true;
        p.bands[0] = {BiquadType::Peaking, 140.0, 1.20, -1.8};
        p.bands[1] = {BiquadType::Peaking, 3600.0, 1.80, +3.4};
        p.bands[2] = {BiquadType::Peaking, 7800.0, 2.40, +2.2};
        out.push_back(std::move(p));
    }

    // 4. Apple AirPods Pro 2 (In-ear balanced target)
    {
        DspProfile p{};
        p.id = "autoeq-airpods-pro-2";
        p.name = "Apple AirPods Pro 2 (Neutral Reference)";
        p.eq_enabled = true;
        p.preamp_db = -2.0;
        p.crossfeed_enabled = false;
        p.bands[0] = {BiquadType::LowShelf, 80.0, 0.71, -1.2};
        p.bands[1] = {BiquadType::Peaking, 2800.0, 1.60, +1.6};
        p.bands[2] = {BiquadType::HighShelf, 10000.0, 0.71, +1.4};
        out.push_back(std::move(p));
    }

    // 5. Beyerdynamic DT 990 Pro (Tame 8.5 kHz treble peak)
    {
        DspProfile p{};
        p.id = "autoeq-dt990-pro";
        p.name = "Beyerdynamic DT 990 Pro (De-Sibilant)";
        p.eq_enabled = true;
        p.preamp_db = -3.5;
        p.crossfeed_enabled = true;
        p.bands[0] = {BiquadType::LowShelf, 85.0, 0.71, +3.2};
        p.bands[1] = {BiquadType::Peaking, 180.0, 1.10, -2.8};
        p.bands[2] = {BiquadType::Peaking, 8400.0, 3.20, -6.4};
        out.push_back(std::move(p));
    }

    // 6. Desktop / Studio Monitors (100% bit-transparent flat pass: EQ OFF, crossfeed OFF, limiter OFF)
    {
        DspProfile p{};
        p.id = "monitors-neutral";
        p.name = "Studio Monitors (Transparent)";
        p.eq_enabled = false;
        p.preamp_db = 0.0;
        p.crossfeed_enabled = false;
        p.true_peak_limiter_enabled = false;
        out.push_back(std::move(p));
    }

    // 7. Audio-Technica ATH-M50x (Smooth V-shape + open midrange)
    {
        DspProfile p{};
        p.id = "autoeq-ath-m50x";
        p.name = "Audio-Technica ATH-M50x";
        p.eq_enabled = true;
        p.preamp_db = -3.8;
        p.crossfeed_enabled = true;
        p.bands[0] = {BiquadType::Peaking, 110.0, 0.90, -2.6};
        p.bands[1] = {BiquadType::Peaking, 360.0, 1.20, +2.4};
        p.bands[2] = {BiquadType::Peaking, 4800.0, 2.40, -3.2};
        p.bands[3] = {BiquadType::HighShelf, 10000.0, 0.71, +1.5};
        out.push_back(std::move(p));
    }

    // 8. HyperX Cloud / Gaming Headsets (Clear vocals & tighter sub-bass)
    {
        DspProfile p{};
        p.id = "autoeq-gaming-headset";
        p.name = "Gaming Headsets (HyperX / SteelSeries)";
        p.eq_enabled = true;
        p.preamp_db = -3.4;
        p.crossfeed_enabled = true;
        p.bands[0] = {BiquadType::LowShelf, 75.0, 0.71, +2.8};
        p.bands[1] = {BiquadType::Peaking, 220.0, 1.00, -3.0};
        p.bands[2] = {BiquadType::Peaking, 3200.0, 1.80, +2.6};
        out.push_back(std::move(p));
    }

    // 9. Bose QuietComfort Ultra (Clean bass + crisp air)
    {
        DspProfile p{};
        p.id = "autoeq-bose-qc-ultra";
        p.name = "Bose QuietComfort Ultra";
        p.eq_enabled = true;
        p.preamp_db = -3.2;
        p.crossfeed_enabled = true;
        p.bands[0] = {BiquadType::Peaking, 130.0, 0.95, -2.8};
        p.bands[1] = {BiquadType::Peaking, 2600.0, 1.50, +2.9};
        p.bands[2] = {BiquadType::HighShelf, 9500.0, 0.71, +1.8};
        out.push_back(std::move(p));
    }

    // 10. Moondrop / Harman In-Ear Monitors (Balanced IEM reference)
    {
        DspProfile p{};
        p.id = "autoeq-harman-iem";
        p.name = "In-Ear Monitors (Harman IEM)";
        p.eq_enabled = true;
        p.preamp_db = -2.4;
        p.crossfeed_enabled = false;
        p.bands[0] = {BiquadType::LowShelf, 90.0, 0.71, +2.2};
        p.bands[1] = {BiquadType::Peaking, 2500.0, 1.90, -1.8};
        p.bands[2] = {BiquadType::HighShelf, 11000.0, 0.71, +1.2};
        out.push_back(std::move(p));
    }

    // 11. Warm Bass Boost (Hip-Hop, Trap & R&B punch without mud)
    {
        DspProfile p{};
        p.id = "eq-bass-boost";
        p.name = "Deep Bass Boost (Hip-Hop & Trap)";
        p.eq_enabled = true;
        p.preamp_db = -4.8;
        p.crossfeed_enabled = false;
        p.bands[0] = {BiquadType::LowShelf, 85.0, 0.71, +4.6};
        p.bands[1] = {BiquadType::Peaking, 240.0, 1.30, -1.6};
        p.bands[2] = {BiquadType::HighShelf, 9000.0, 0.71, +1.4};
        out.push_back(std::move(p));
    }

    // 12. Vocal & Acoustic Clarity (Forward voices & crisp instruments)
    {
        DspProfile p{};
        p.id = "eq-vocal-clarity";
        p.name = "Vocal & Acoustic Clarity";
        p.eq_enabled = true;
        p.preamp_db = -3.2;
        p.crossfeed_enabled = true;
        p.bands[0] = {BiquadType::Peaking, 160.0, 1.00, -1.8};
        p.bands[1] = {BiquadType::Peaking, 2800.0, 1.40, +3.0};
        p.bands[2] = {BiquadType::HighShelf, 8500.0, 0.71, +1.6};
        out.push_back(std::move(p));
    }

    return out;
}

std::optional<DspProfile> match_profile_for_device_name(std::string_view endpoint_name) {
    const std::string lower = to_lower_ascii(endpoint_name);
    const auto profiles = builtin_autoeq_profiles();

    auto find_by_id = [&](std::string_view id) -> std::optional<DspProfile> {
        for (const auto& p : profiles) {
            if (p.id == id) return p;
        }
        return std::nullopt;
    };

    if (lower.find("hd 600") != std::string::npos || lower.find("hd600") != std::string::npos) {
        return find_by_id("autoeq-sennheiser-hd600");
    }
    if (lower.find("wh-1000xm5") != std::string::npos || lower.find("xm5") != std::string::npos) {
        return find_by_id("autoeq-sony-wh1000xm5");
    }
    if (lower.find("airpods max") != std::string::npos) {
        return find_by_id("autoeq-airpods-max");
    }
    if (lower.find("airpods pro") != std::string::npos) {
        return find_by_id("autoeq-airpods-pro-2");
    }
    if (lower.find("dt 990") != std::string::npos || lower.find("dt990") != std::string::npos) {
        return find_by_id("autoeq-dt990-pro");
    }
    if (lower.find("m50x") != std::string::npos || lower.find("ath-m50") != std::string::npos) {
        return find_by_id("autoeq-ath-m50x");
    }
    if (lower.find("hyperx") != std::string::npos || lower.find("steelseries") != std::string::npos ||
        lower.find("arctis") != std::string::npos || lower.find("cloud") != std::string::npos) {
        return find_by_id("autoeq-gaming-headset");
    }
    if (lower.find("bose") != std::string::npos || lower.find("quietcomfort") != std::string::npos) {
        return find_by_id("autoeq-bose-qc-ultra");
    }
    if (lower.find("speaker") != std::string::npos || lower.find("monitor") != std::string::npos) {
        return find_by_id("monitors-neutral");
    }
    return std::nullopt;
}

double compute_atmos_match_gain_db(
    double measured_atmos_lufs,
    double target_stereo_lufs,
    double max_boost_db) noexcept {
    if (!std::isfinite(measured_atmos_lufs) || measured_atmos_lufs <= -60.0) {
        return 0.0;
    }
    const double raw_delta = target_stereo_lufs - measured_atmos_lufs;
    // Soft-knee rolloff approaching max_boost_db so quiet acoustic tracks are not over-pushed.
    const double clamped = std::clamp(raw_delta, -12.0, max_boost_db);
    if (clamped > max_boost_db - 2.0) {
        const double excess = clamped - (max_boost_db - 2.0);
        return (max_boost_db - 2.0) + excess * 0.5;
    }
    return clamped;
}

SignalPathReport build_signal_path_report(
    const StreamFormatInfo& source,
    const StreamFormatInfo& output_endpoint,
    std::string_view endpoint_name,
    const DspProfile& active_profile,
    double momentary_lufs) {
    SignalPathReport r{};
    r.source = source;
    r.output_endpoint = output_endpoint;
    r.endpoint_name = std::string(endpoint_name);
    r.momentary_lufs = momentary_lufs;
    r.applied_preamp_db = active_profile.preamp_db;
    r.applied_atmos_gain_db = active_profile.atmos_leveler_enabled ? active_profile.atmos_gain_db : 0.0;

    if (active_profile.atmos_leveler_enabled) r.active_dsp_stages.push_back("BS.1770 Atmos Leveler");
    if (active_profile.eq_enabled) r.active_dsp_stages.push_back("Parametric AutoEQ (" + active_profile.name + ")");
    if (active_profile.iso226_loudness_enabled) r.active_dsp_stages.push_back("ISO 226 Loudness");
    if (active_profile.crossfeed_enabled) r.active_dsp_stages.push_back("BS2B Crossfeed");
    if (active_profile.true_peak_limiter_enabled) r.active_dsp_stages.push_back("4x True-Peak Limiter");

    if (source.sample_rate_hz == 0 || output_endpoint.sample_rate_hz == 0) {
        r.health = SignalPathHealth::Unknown;
        r.health_summary = "Sample rate unavailable; cannot verify resampling status.";
    } else if (source.sample_rate_hz > output_endpoint.sample_rate_hz) {
        r.health = SignalPathHealth::ResamplingWarning;
        r.health_summary = "Windows mixer (" + std::to_string(output_endpoint.sample_rate_hz) +
                           " Hz) is downsampling source (" + std::to_string(source.sample_rate_hz) + " Hz).";
    } else if (source.bit_depth > 0 && output_endpoint.bit_depth > 0 &&
               source.bit_depth > output_endpoint.bit_depth) {
        r.health = SignalPathHealth::ResamplingWarning;
        r.health_summary = "Output bit depth (" + std::to_string(output_endpoint.bit_depth) +
                           "-bit) is lower than source (" + std::to_string(source.bit_depth) + "-bit).";
    } else {
        r.health = SignalPathHealth::Clean;
        r.health_summary = "Source rate preserved through active output endpoint.";
    }

    return r;
}

RealTimeDspGraph::BiquadCoeffs RealTimeDspGraph::design_biquad(const EqBandSpec& spec, double fs) noexcept {
    if (spec.type == BiquadType::Bypass || fs <= 0.0) {
        return BiquadCoeffs{};
    }

    const double f0 = std::clamp(spec.freq_hz, 10.0, fs * 0.48);
    const double q = std::clamp(spec.q, 0.1, 24.0);
    const double w0 = 2.0 * kPi * f0 / fs;
    const double cos_w0 = std::cos(w0);
    const double sin_w0 = std::sin(w0);
    const double alpha = sin_w0 / (2.0 * q);
    const double a = std::pow(10.0, std::clamp(spec.gain_db, -24.0, 24.0) / 40.0);

    double b0 = 1.0, b1 = 0.0, b2 = 0.0;
    double a0 = 1.0, a1 = 0.0, a2 = 0.0;

    switch (spec.type) {
        case BiquadType::Peaking:
            b0 = 1.0 + alpha * a;
            b1 = -2.0 * cos_w0;
            b2 = 1.0 - alpha * a;
            a0 = 1.0 + alpha / a;
            a1 = -2.0 * cos_w0;
            a2 = 1.0 - alpha / a;
            break;
        case BiquadType::LowShelf: {
            const double two_sqrt_a_alpha = 2.0 * std::sqrt(a) * alpha;
            b0 = a * ((a + 1.0) - (a - 1.0) * cos_w0 + two_sqrt_a_alpha);
            b1 = 2.0 * a * ((a - 1.0) - (a + 1.0) * cos_w0);
            b2 = a * ((a + 1.0) - (a - 1.0) * cos_w0 - two_sqrt_a_alpha);
            a0 = (a + 1.0) + (a - 1.0) * cos_w0 + two_sqrt_a_alpha;
            a1 = -2.0 * ((a - 1.0) + (a + 1.0) * cos_w0);
            a2 = (a + 1.0) + (a - 1.0) * cos_w0 - two_sqrt_a_alpha;
            break;
        }
        case BiquadType::HighShelf: {
            const double two_sqrt_a_alpha = 2.0 * std::sqrt(a) * alpha;
            b0 = a * ((a + 1.0) + (a - 1.0) * cos_w0 + two_sqrt_a_alpha);
            b1 = -2.0 * a * ((a - 1.0) + (a + 1.0) * cos_w0);
            b2 = a * ((a + 1.0) + (a - 1.0) * cos_w0 - two_sqrt_a_alpha);
            a0 = (a + 1.0) - (a - 1.0) * cos_w0 + two_sqrt_a_alpha;
            a1 = 2.0 * ((a - 1.0) - (a + 1.0) * cos_w0);
            a2 = (a + 1.0) - (a - 1.0) * cos_w0 - two_sqrt_a_alpha;
            break;
        }
        case BiquadType::HighPass:
            b0 = (1.0 + cos_w0) * 0.5;
            b1 = -(1.0 + cos_w0);
            b2 = (1.0 + cos_w0) * 0.5;
            a0 = 1.0 + alpha;
            a1 = -2.0 * cos_w0;
            a2 = 1.0 - alpha;
            break;
        case BiquadType::LowPass:
            b0 = (1.0 - cos_w0) * 0.5;
            b1 = 1.0 - cos_w0;
            b2 = (1.0 - cos_w0) * 0.5;
            a0 = 1.0 + alpha;
            a1 = -2.0 * cos_w0;
            a2 = 1.0 - alpha;
            break;
        case BiquadType::Bypass:
            break;
    }

    const double inv_a0 = 1.0 / a0;
    return BiquadCoeffs{b0 * inv_a0, b1 * inv_a0, b2 * inv_a0, a1 * inv_a0, a2 * inv_a0};
}

void RealTimeDspGraph::prepare(double sample_rate_hz) noexcept {
    const double fs = std::clamp(sample_rate_hz, 8000.0, 384000.0);
    sample_rate_hz_.store(fs, std::memory_order_release);
    crossfade_total_ = static_cast<std::size_t>(std::max(1.0, fs * 0.015)); // 15 ms de-zip
    crossfade_remaining_ = 0;

    for (auto& st : eq_state_l_) st.reset();
    for (auto& st : eq_state_r_) st.reset();
    iso_low_l_.reset(); iso_low_r_.reset();
    iso_high_l_.reset(); iso_high_r_.reset();
    xf_l_.reset(); xf_r_.reset();
    kw1_l_.reset(); kw1_r_.reset();
    kw2_l_.reset(); kw2_r_.reset();
    hist_l_.fill(0.0);
    hist_r_.fill(0.0);
    limiter_gain_ = 1.0;

    // ITU-R BS.1770-4 K-weighting approximation generalized cleanly for arbitrary sample rate.
    kweight_shelf_ = design_biquad(EqBandSpec{BiquadType::HighShelf, 1681.97, 0.7071, +4.0}, fs);
    kweight_hp_ = design_biquad(EqBandSpec{BiquadType::HighPass, 38.135, 0.5003, 0.0}, fs);

    // Recompile active filter coefficients for the new sample rate (zero allocations!)
    // so switching 48 kHz <-> 192 kHz never runs biquads with stale filter frequencies!
    if (current_params_.generation > 0 && std::abs(current_params_.compiled_sample_rate_hz - fs) > 1.0) {
        compile_raw_into(current_params_.raw, fs, current_params_, current_params_.generation);
    }
}

void RealTimeDspGraph::compile_raw_into(
    const RawProfileParams& raw,
    double fs,
    CompiledParamBlock& dst,
    std::uint64_t gen) noexcept {
    dst.raw = raw;
    dst.compiled_sample_rate_hz = fs;
    dst.eq_enabled = raw.eq_enabled;
    for (std::size_t i = 0; i < kMaxEqBands; ++i) {
        dst.eq_bands[i] = design_biquad(raw.bands[i], fs);
    }

    // ISO 226 loudness compensation proportional to quiet-listening attenuation.
    const double quiet_db = std::clamp(-raw.volume_attenuation_db, 0.0, 40.0);
    dst.iso_enabled = raw.iso226_loudness_enabled && quiet_db > 1.0;
    const double bass_boost = quiet_db * 0.22; // up to +8.8 dB at -40 dB quiet listening
    const double air_boost = quiet_db * 0.08;  // gentle +3.2 dB air shelf
    dst.iso_low = design_biquad(EqBandSpec{BiquadType::LowShelf, 90.0, 0.65, bass_boost}, fs);
    dst.iso_high = design_biquad(EqBandSpec{BiquadType::HighShelf, 9500.0, 0.70, air_boost}, fs);

    // Bauer / BS2B crossfeed (700 Hz, 4.5 dB feed)
    dst.crossfeed_enabled = raw.crossfeed_enabled;
    dst.xf_lowpass = design_biquad(EqBandSpec{BiquadType::LowPass, 700.0, 0.7071, 0.0}, fs);
    dst.xf_cross_gain = 0.28;
    dst.xf_direct_gain = 0.86;

    const double total_gain_db = std::clamp(
        raw.preamp_db + (raw.atmos_leveler_enabled ? raw.atmos_gain_db : 0.0),
        -24.0,
        +15.0);
    dst.linear_gain = db_to_linear(total_gain_db);
    dst.limiter_enabled = raw.true_peak_limiter_enabled;
    dst.ceiling_linear = db_to_linear(std::clamp(raw.ceiling_dbtp, -6.0, -0.05));
    dst.generation = gen;
}

void RealTimeDspGraph::compile_into(const DspProfile& profile, CompiledParamBlock& dst, std::uint64_t gen) const noexcept {
    RawProfileParams raw{};
    raw.eq_enabled = profile.eq_enabled;
    raw.bands = profile.bands;
    raw.preamp_db = profile.preamp_db;
    raw.crossfeed_enabled = profile.crossfeed_enabled;
    raw.iso226_loudness_enabled = profile.iso226_loudness_enabled;
    raw.volume_attenuation_db = profile.volume_attenuation_db;
    raw.atmos_leveler_enabled = profile.atmos_leveler_enabled;
    raw.atmos_gain_db = profile.atmos_gain_db;
    raw.true_peak_limiter_enabled = profile.true_peak_limiter_enabled;
    raw.ceiling_dbtp = profile.ceiling_dbtp;
    compile_raw_into(raw, sample_rate_hz_.load(std::memory_order_acquire), dst, gen);
}

void RealTimeDspGraph::stage_profile(const DspProfile& profile) noexcept {
    const std::uint32_t active = staged_active_idx_.load(std::memory_order_acquire);
    const std::uint32_t next = 1u - active;
    const std::uint64_t next_gen = staged_generation_.load(std::memory_order_relaxed) + 1u;
    compile_into(profile, staged_slots_[next], next_gen);
    staged_active_idx_.store(next, std::memory_order_release);
    staged_generation_.store(next_gen, std::memory_order_release);
}

void RealTimeDspGraph::process_interleaved_stereo(float* interleaved_lr, std::size_t frame_count) noexcept {
    if (!interleaved_lr || frame_count == 0) return;

    const double fs = sample_rate_hz_.load(std::memory_order_acquire);

    // Lock-free poll for newly staged parameter block.
    const std::uint64_t staged_gen = staged_generation_.load(std::memory_order_acquire);
    if (staged_gen != current_params_.generation) {
        const std::uint32_t idx = staged_active_idx_.load(std::memory_order_acquire);
        prev_params_ = current_params_;
        current_params_ = staged_slots_[idx];
        if (std::abs(current_params_.compiled_sample_rate_hz - fs) > 1.0) {
            compile_raw_into(current_params_.raw, fs, current_params_, current_params_.generation);
        }
        crossfade_remaining_ = (prev_params_.generation == 0) ? 0u : crossfade_total_;
    }

    const bool bit_transparent =
        !current_params_.eq_enabled &&
        !current_params_.iso_enabled &&
        !current_params_.crossfeed_enabled &&
        !current_params_.limiter_enabled &&
        std::abs(current_params_.linear_gain - 1.0) < 1e-6 &&
        crossfade_remaining_ == 0u;

    double sum_sq_l = 0.0;
    double sum_sq_r = 0.0;
    double sum_prod_lr = 0.0;
    double sum_kw = 0.0;
    double max_peak_l = 0.0;
    double max_peak_r = 0.0;

    if (bit_transparent) {
        // 100% bit-exact pass-through: NEVER modifies interleaved_lr samples!
        for (std::size_t i = 0; i < frame_count; ++i) {
            double l = static_cast<double>(interleaved_lr[2 * i]);
            double r = static_cast<double>(interleaved_lr[2 * i + 1]);
            if (!std::isfinite(l)) l = 0.0;
            if (!std::isfinite(r)) r = 0.0;
            max_peak_l = std::max(max_peak_l, std::abs(l));
            max_peak_r = std::max(max_peak_r, std::abs(r));
            sum_sq_l += l * l;
            sum_sq_r += r * r;
            sum_prod_lr += l * r;
            const double kl = kw2_l_.tick(kw1_l_.tick(l, kweight_shelf_), kweight_hp_);
            const double kr = kw2_r_.tick(kw1_r_.tick(r, kweight_shelf_), kweight_hp_);
            sum_kw += (kl * kl + kr * kr);
        }
    } else {
        // Limiter release coefficient (~60 ms release time constant)
        const double release_coeff = std::exp(-1.0 / (0.060 * fs));

        for (std::size_t i = 0; i < frame_count; ++i) {
            double l = static_cast<double>(interleaved_lr[2 * i]);
            double r = static_cast<double>(interleaved_lr[2 * i + 1]);
            if (!std::isfinite(l)) l = 0.0;
            if (!std::isfinite(r)) r = 0.0;

            // Apply active gain with smooth 15 ms de-zipping crossfade on profile change.
            double gain = current_params_.linear_gain;
            if (crossfade_remaining_ > 0) {
                const double alpha = 1.0 - (static_cast<double>(crossfade_remaining_) / static_cast<double>(crossfade_total_));
                gain = prev_params_.linear_gain + (current_params_.linear_gain - prev_params_.linear_gain) * alpha;
                --crossfade_remaining_;
            }
            l *= gain;
            r *= gain;

            // 10-band parametric EQ
            if (current_params_.eq_enabled) {
                for (std::size_t b = 0; b < kMaxEqBands; ++b) {
                    const auto& c = current_params_.eq_bands[b];
                    if (c.b0 == 1.0 && c.b1 == 0.0 && c.b2 == 0.0 && c.a1 == 0.0 && c.a2 == 0.0) continue;
                    l = eq_state_l_[b].tick(l, c);
                    r = eq_state_r_[b].tick(r, c);
                }
            }

            // ISO 226 psychoacoustic loudness compensation
            if (current_params_.iso_enabled) {
                l = iso_high_l_.tick(iso_low_l_.tick(l, current_params_.iso_low), current_params_.iso_high);
                r = iso_high_r_.tick(iso_low_r_.tick(r, current_params_.iso_low), current_params_.iso_high);
            }

            // Bauer / BS2B stereo headphone crossfeed
            if (current_params_.crossfeed_enabled) {
                const double low_l = xf_l_.tick(l, current_params_.xf_lowpass);
                const double low_r = xf_r_.tick(r, current_params_.xf_lowpass);
                const double out_l = l * current_params_.xf_direct_gain + low_r * current_params_.xf_cross_gain;
                const double out_r = r * current_params_.xf_direct_gain + low_l * current_params_.xf_cross_gain;
                l = out_l;
                r = out_r;
            }

            // 4x oversampled true-peak safety limiter
            if (current_params_.limiter_enabled) {
                hist_l_[0] = hist_l_[1]; hist_l_[1] = hist_l_[2]; hist_l_[2] = hist_l_[3]; hist_l_[3] = l;
                hist_r_[0] = hist_r_[1]; hist_r_[1] = hist_r_[2]; hist_r_[2] = hist_r_[3]; hist_r_[3] = r;

                const double tp = std::max(estimate_true_peak_4x(hist_l_), estimate_true_peak_4x(hist_r_));
                const double target_g = (tp > current_params_.ceiling_linear && tp > 1e-12)
                                            ? (current_params_.ceiling_linear / tp)
                                            : 1.0;
                if (target_g < limiter_gain_) {
                    limiter_gain_ = target_g; // Instant attack catches inter-sample overs
                } else {
                    limiter_gain_ = target_g + (limiter_gain_ - target_g) * release_coeff;
                }
                l *= limiter_gain_;
                r *= limiter_gain_;

                // Hard safety clamp guarantee at ceiling
                l = std::clamp(l, -current_params_.ceiling_linear, current_params_.ceiling_linear);
                r = std::clamp(r, -current_params_.ceiling_linear, current_params_.ceiling_linear);
            }

            l = flush_denormal(l);
            r = flush_denormal(r);

            interleaved_lr[2 * i] = static_cast<float>(l);
            interleaved_lr[2 * i + 1] = static_cast<float>(r);

            // Telemetry accumulation (BS.1770 K-weighted energy + stereo correlation + peaks)
            max_peak_l = std::max(max_peak_l, std::abs(l));
            max_peak_r = std::max(max_peak_r, std::abs(r));
            sum_sq_l += l * l;
            sum_sq_r += r * r;
            sum_prod_lr += l * r;

            const double kl = kw2_l_.tick(kw1_l_.tick(l, kweight_shelf_), kweight_hp_);
            const double kr = kw2_r_.tick(kw1_r_.tick(r, kweight_shelf_), kweight_hp_);
            sum_kw += (kl * kl + kr * kr);
        }
    }

    const double inv_n = 1.0 / static_cast<double>(frame_count);
    const double rms_l = std::sqrt(sum_sq_l * inv_n);
    const double rms_r = std::sqrt(sum_sq_r * inv_n);
    const double mean_kw = sum_kw * inv_n;
    const double lufs = (mean_kw > 1e-12) ? (-0.691 + 10.0 * std::log10(mean_kw)) : -70.0;
    const double denom = std::sqrt(sum_sq_l * sum_sq_r);
    const double corr = (denom > 1e-12) ? std::clamp(sum_prod_lr / denom, -1.0, 1.0) : 1.0;

    const double inst_energy = std::clamp((rms_l + rms_r) * 0.85, 0.0, 1.0);
    smoothed_low_energy_ = smoothed_low_energy_ * 0.8 + inst_energy * 0.2;

    telemetry_.try_push(AudioTelemetryFrame{
        .peak_l = static_cast<float>(max_peak_l),
        .peak_r = static_cast<float>(max_peak_r),
        .rms_l = static_cast<float>(rms_l),
        .rms_r = static_cast<float>(rms_r),
        .momentary_lufs = static_cast<float>(lufs),
        .phase_correlation = static_cast<float>(corr),
        .low_energy = static_cast<float>(smoothed_low_energy_),
        .sequence = ++telemetry_seq_,
    });
}

} // namespace betteram::core
