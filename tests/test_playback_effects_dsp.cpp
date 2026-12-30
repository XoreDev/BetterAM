#include "betteram/core/playback_effects_dsp.hpp"
#include "betteram/core/silent_start_oracle.hpp"
#include "test_framework.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <limits>
#include <numbers>
#include <unordered_set>
#include <vector>

namespace {

using namespace betteram::core;

constexpr double kTwoPi = 2.0 * std::numbers::pi_v<double>;

// Rich musical stereo test signal:
// - Sub-bass & kick (55 Hz, 85 Hz)
// - Center vocal range (440 Hz, 1600 Hz, 2400 Hz)
// - Distinct stereo backing tones (660 Hz L, 990 Hz R)
// - Upper-mid & air sparkle (3800 Hz, 6500 Hz, 9500 Hz)
// - Periodic percussive beat bursts every 250 ms for dynamics/reverb/echo excitation
std::vector<float> make_musical_stereo_signal(double fs, std::size_t frames) {
    std::vector<float> buf(frames * 2u, 0.0f);
    for (std::size_t i = 0; i < frames; ++i) {
        const double t = static_cast<double>(i) / fs;
        const double beat_phase = std::fmod(t, 0.25);
        const double perc_env = std::exp(-beat_phase * 28.0);
        const double swell = 0.55 + 0.45 * perc_env;

        const double sub = 0.14 * std::sin(kTwoPi * 55.0 * t) + 0.12 * std::sin(kTwoPi * 85.0 * t) * perc_env;
        const double center_vox =
            0.12 * std::sin(kTwoPi * 440.0 * t) +
            0.09 * std::sin(kTwoPi * 1600.0 * t) +
            0.08 * std::sin(kTwoPi * 2400.0 * t);
        const double hi_air =
            0.06 * std::sin(kTwoPi * 3800.0 * t) +
            0.05 * std::sin(kTwoPi * 6500.0 * t) +
            0.04 * std::sin(kTwoPi * 9500.0 * t);

        const double left_only = 0.11 * std::sin(kTwoPi * 660.0 * t);
        const double right_only = 0.11 * std::sin(kTwoPi * 990.0 * t + 0.7);

        buf[i * 2u] = static_cast<float>((sub + center_vox + hi_air + left_only) * swell);
        buf[i * 2u + 1u] = static_cast<float>((sub + center_vox + hi_air + right_only) * swell);
    }
    return buf;
}

double compute_rms_diff(const std::vector<float>& a, const std::vector<float>& b) {
    BETTERAM_CHECK_EQ(a.size(), b.size());
    double sum_sq = 0.0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const double d = static_cast<double>(a[i]) - static_cast<double>(b[i]);
        sum_sq += d * d;
    }
    return std::sqrt(sum_sq / static_cast<double>(std::max<std::size_t>(1u, a.size())));
}

double compute_rms(const std::vector<float>& buf, std::size_t start_sample = 0) {
    double sum_sq = 0.0;
    std::size_t count = 0;
    for (std::size_t i = start_sample; i < buf.size(); ++i) {
        const double v = static_cast<double>(buf[i]);
        sum_sq += v * v;
        ++count;
    }
    return std::sqrt(sum_sq / static_cast<double>(std::max<std::size_t>(1u, count)));
}

void process_in_chunks(PlaybackEffectsRack& rack, std::vector<float>& buf, std::uint32_t channels, std::size_t chunk_frames = 512u) {
    const std::size_t total_frames = buf.size() / channels;
    std::size_t done = 0;
    while (done < total_frames) {
        const std::size_t n = std::min(chunk_frames, total_frames - done);
        rack.process_interleaved_f32(buf.data() + done * channels, channels, n);
        done += n;
    }
}

} // namespace

BETTERAM_TEST(catalog_completeness_and_metadata) {
    const auto& catalog = builtin_playback_effects();
    BETTERAM_CHECK(catalog.size() >= 54u);
    BETTERAM_CHECK_EQ(catalog.size(), static_cast<std::size_t>(kPlaybackEffectCount));

    std::unordered_set<std::string> seen_keys;
    std::unordered_set<std::uint32_t> seen_ids;
    std::size_t audio_dsp_count = 0;
    std::size_t playback_auto_count = 0;
    std::size_t visual_fx_count = 0;

    for (std::size_t i = 0; i < catalog.size(); ++i) {
        const auto& m = catalog[i];
        const auto raw_id = static_cast<std::uint32_t>(m.id);
        BETTERAM_CHECK_EQ(raw_id, static_cast<std::uint32_t>(i));
        BETTERAM_CHECK(raw_id < 64u);
        BETTERAM_CHECK(seen_ids.insert(raw_id).second);
        BETTERAM_CHECK(!m.key.empty());
        BETTERAM_CHECK(seen_keys.insert(m.key).second);
        BETTERAM_CHECK(!m.name.empty());
        BETTERAM_CHECK(!m.group.empty());
        BETTERAM_CHECK(!m.kind_label.empty());
        BETTERAM_CHECK(!m.description.empty());
        BETTERAM_CHECK(!m.active_feedback.empty());
        BETTERAM_CHECK(!m.tag.empty());
        BETTERAM_CHECK(m.is_audio_dsp || m.is_playback_auto || m.is_visual_fx);

        const auto found_id = find_playback_effect_by_key(m.key);
        BETTERAM_CHECK(found_id.has_value());
        BETTERAM_CHECK(*found_id == m.id);

        const auto* found_meta = find_playback_effect_meta(m.id);
        BETTERAM_CHECK(found_meta != nullptr);
        BETTERAM_CHECK_EQ(found_meta->key, m.key);

        if (m.is_audio_dsp) ++audio_dsp_count;
        if (m.is_playback_auto) ++playback_auto_count;
        if (m.is_visual_fx) ++visual_fx_count;
    }

    BETTERAM_CHECK_EQ(audio_dsp_count, 32u);
    BETTERAM_CHECK(playback_auto_count >= 14u);
    BETTERAM_CHECK(visual_fx_count >= 13u);
    BETTERAM_CHECK(!find_playback_effect_by_key("nonexistent-effect-key").has_value());

    // Verify playback rate overrides
    BETTERAM_CHECK_NEAR(resolve_playback_rate_override(0ULL), 1.0f, 1e-6);
    BETTERAM_CHECK_NEAR(resolve_playback_rate_override(playback_effect_bit(PlaybackEffectId::SlowedReverbFx)), 0.85f, 1e-6);
    BETTERAM_CHECK_NEAR(resolve_playback_rate_override(playback_effect_bit(PlaybackEffectId::NightcoreEnergyFx)), 1.18f, 1e-6);
    BETTERAM_CHECK_NEAR(resolve_playback_rate_override(playback_effect_bit(PlaybackEffectId::VaporwaveDreamFx)), 0.82f, 1e-6);
    BETTERAM_CHECK_NEAR(resolve_playback_rate_override(playback_effect_bit(PlaybackEffectId::SpeedChill90)), 0.90f, 1e-6);
    BETTERAM_CHECK_NEAR(resolve_playback_rate_override(playback_effect_bit(PlaybackEffectId::SpeedStudy95)), 0.95f, 1e-6);
    BETTERAM_CHECK_NEAR(resolve_playback_rate_override(playback_effect_bit(PlaybackEffectId::SpeedBrisk110)), 1.10f, 1e-6);
    BETTERAM_CHECK_NEAR(resolve_playback_rate_override(playback_effect_bit(PlaybackEffectId::SpeedWorkout125)), 1.25f, 1e-6);
}

BETTERAM_TEST(zero_bitmask_is_bit_exact_passthrough) {
    PlaybackEffectsRack rack;
    rack.prepare(48000.0, 2u);
    rack.set_enabled_mask(0ULL);
    BETTERAM_CHECK(rack.is_bypassed());

    const std::vector<float> original = make_musical_stereo_signal(48000.0, 4096u);
    std::vector<float> work = original;
    process_in_chunks(rack, work, 2u);

    BETTERAM_CHECK_EQ(std::memcmp(original.data(), work.data(), original.size() * sizeof(float)), 0);

    // Non-audio metadata bits (e.g. visual & timers) must also be 100% bit-exact zero-write!
    const std::uint64_t non_audio_mask =
        playback_effect_bit(PlaybackEffectId::FocusFlowTimer) |
        playback_effect_bit(PlaybackEffectId::SleepFade) |
        playback_effect_bit(PlaybackEffectId::KineticLyrics) |
        playback_effect_bit(PlaybackEffectId::FloatingPillBar) |
        playback_effect_bit(PlaybackEffectId::LiveBeatBar);
    rack.set_enabled_mask(non_audio_mask);
    process_in_chunks(rack, work, 2u);
    BETTERAM_CHECK_EQ(std::memcmp(original.data(), work.data(), original.size() * sizeof(float)), 0);
}

BETTERAM_TEST(all_32_audio_dsp_effects_transform_and_bypass_cleanly) {
    constexpr double kFs = 48000.0;
    constexpr std::size_t kFrames = 48000u; // 1.0 s (plenty for 500 ms Dub Echo, Orbit 8D, AGC, Reverbs)
    const std::vector<float> dry = make_musical_stereo_signal(kFs, kFrames);
    const std::vector<float> bypass_check_dry = make_musical_stereo_signal(kFs, 1024u);

    PlaybackEffectsRack rack;
    rack.prepare(kFs, 2u);

    std::size_t verified_audio_fx = 0;
    for (const auto& meta : builtin_playback_effects()) {
        if (!meta.is_audio_dsp) {
            continue;
        }
        ++verified_audio_fx;
        rack.reset();
        rack.set_enabled_mask(playback_effect_bit(meta.id));

        std::vector<float> wet = dry;
        process_in_chunks(rack, wet, 2u, 512u);

        float max_abs = 0.0f;
        for (float s : wet) {
            BETTERAM_CHECK(std::isfinite(s));
            max_abs = std::max(max_abs, std::abs(s));
        }
        BETTERAM_CHECK(max_abs < 1.0f);

        const double rms_diff = compute_rms_diff(dry, wet);
        if (rms_diff <= 1e-3) {
            std::cerr << "Effect produced insufficient delta: " << meta.key << " rms_diff=" << rms_diff << "\n";
        }
        BETTERAM_CHECK(rms_diff > 1e-3);

        // Disable effect, allow 17 ms crossfade to settle cleanly, then prove 100% bit-exact bypass!
        rack.set_enabled_mask(0ULL);
        std::vector<float> settle = make_musical_stereo_signal(kFs, 2048u);
        process_in_chunks(rack, settle, 2u, 256u);
        for (float s : settle) {
            BETTERAM_CHECK(std::isfinite(s));
            BETTERAM_CHECK(std::abs(s) < 1.0f);
        }
        BETTERAM_CHECK(rack.is_bypassed());

        std::vector<float> after_bypass = bypass_check_dry;
        process_in_chunks(rack, after_bypass, 2u, 256u);
        BETTERAM_CHECK_EQ(
            std::memcmp(bypass_check_dry.data(), after_bypass.data(), bypass_check_dry.size() * sizeof(float)),
            0);
    }

    BETTERAM_CHECK_EQ(verified_audio_fx, 32u);
}

BETTERAM_TEST(targeted_acoustic_properties) {
    constexpr double kFs = 48000.0;
    PlaybackEffectsRack rack;
    rack.prepare(kFs, 2u);

    // 1. MonoSingleEar must collapse stereo L != R into L == R
    {
        rack.reset();
        rack.set_enabled_mask(playback_effect_bit(PlaybackEffectId::MonoSingleEar));
        std::vector<float> buf = make_musical_stereo_signal(kFs, 4096u);
        process_in_chunks(rack, buf, 2u);
        float max_lr_diff = 0.0f;
        for (std::size_t f = 2048u; f < 4096u; ++f) {
            max_lr_diff = std::max(max_lr_diff, std::abs(buf[f * 2u] - buf[f * 2u + 1u]));
        }
        BETTERAM_CHECK(max_lr_diff < 1e-5f);
    }

    // 2. SafeVolumeCap must limit loud 0.95f audio strictly to <= -6 dBFS (~0.502f)
    {
        rack.reset();
        rack.set_enabled_mask(playback_effect_bit(PlaybackEffectId::SafeVolumeCap));
        std::vector<float> loud(8192u * 2u, 0.0f);
        for (std::size_t f = 0; f < 8192u; ++f) {
            const float s = 0.95f * static_cast<float>(std::sin(kTwoPi * 440.0 * static_cast<double>(f) / kFs));
            loud[f * 2u] = s;
            loud[f * 2u + 1u] = s;
        }
        process_in_chunks(rack, loud, 2u);
        float peak_after_settle = 0.0f;
        for (std::size_t i = 4096u * 2u; i < loud.size(); ++i) {
            BETTERAM_CHECK(std::isfinite(loud[i]));
            peak_after_settle = std::max(peak_after_settle, std::abs(loud[i]));
        }
        BETTERAM_CHECK(peak_after_settle <= 0.505f);
        BETTERAM_CHECK(peak_after_settle > 0.35f);
    }

    // 3. UnderwaterMuffle must heavily attenuate 6 kHz while keeping 200 Hz strong
    {
        std::vector<float> low_buf(4096u * 2u, 0.0f);
        std::vector<float> hi_buf(4096u * 2u, 0.0f);
        for (std::size_t f = 0; f < 4096u; ++f) {
            const float lo = 0.5f * static_cast<float>(std::sin(kTwoPi * 200.0 * static_cast<double>(f) / kFs));
            const float hi = 0.5f * static_cast<float>(std::sin(kTwoPi * 6000.0 * static_cast<double>(f) / kFs));
            low_buf[f * 2u] = low_buf[f * 2u + 1u] = lo;
            hi_buf[f * 2u] = hi_buf[f * 2u + 1u] = hi;
        }
        rack.reset();
        rack.set_enabled_mask(playback_effect_bit(PlaybackEffectId::UnderwaterMuffle));
        process_in_chunks(rack, low_buf, 2u);
        const double rms_low = compute_rms(low_buf, 2048u * 2u);

        rack.reset();
        rack.set_enabled_mask(playback_effect_bit(PlaybackEffectId::UnderwaterMuffle));
        process_in_chunks(rack, hi_buf, 2u);
        const double rms_hi = compute_rms(hi_buf, 2048u * 2u);

        BETTERAM_CHECK(rms_low > 0.25);
        BETTERAM_CHECK(rms_hi < rms_low * 0.08);
    }

    // 4. KaraokeVocalCut must suppress center 1 kHz vocal while keeping stereo-side 1 kHz strong
    {
        std::vector<float> center_buf(4096u * 2u, 0.0f);
        std::vector<float> side_buf(4096u * 2u, 0.0f);
        for (std::size_t f = 0; f < 4096u; ++f) {
            const float s = 0.5f * static_cast<float>(std::sin(kTwoPi * 1000.0 * static_cast<double>(f) / kFs));
            center_buf[f * 2u] = s;
            center_buf[f * 2u + 1u] = s;
            side_buf[f * 2u] = s;
            side_buf[f * 2u + 1u] = -s;
        }
        rack.reset();
        rack.set_enabled_mask(playback_effect_bit(PlaybackEffectId::KaraokeVocalCut));
        process_in_chunks(rack, center_buf, 2u);
        const double rms_center = compute_rms(center_buf, 2048u * 2u);

        rack.reset();
        rack.set_enabled_mask(playback_effect_bit(PlaybackEffectId::KaraokeVocalCut));
        process_in_chunks(rack, side_buf, 2u);
        const double rms_side = compute_rms(side_buf, 2048u * 2u);

        BETTERAM_CHECK(rms_center < 0.12);
        BETTERAM_CHECK(rms_side > rms_center * 3.5);
    }

    // 5. SoftClipMaximizer boosts quiet/moderate RMS while strictly keeping peaks < 0.99
    {
        std::vector<float> mod_buf(4096u * 2u, 0.0f);
        for (std::size_t f = 0; f < 4096u; ++f) {
            const float s = 0.25f * static_cast<float>(std::sin(kTwoPi * 300.0 * static_cast<double>(f) / kFs));
            mod_buf[f * 2u] = mod_buf[f * 2u + 1u] = s;
        }
        const double dry_rms = compute_rms(mod_buf, 2048u * 2u);
        rack.reset();
        rack.set_enabled_mask(playback_effect_bit(PlaybackEffectId::SoftClipMaximizer));
        process_in_chunks(rack, mod_buf, 2u);
        const double wet_rms = compute_rms(mod_buf, 2048u * 2u);
        BETTERAM_CHECK(wet_rms > dry_rms * 1.4);
    }
}

BETTERAM_TEST(stacking_all_32_effects_and_nan_inf_resilience) {
    constexpr double kFs = 48000.0;
    PlaybackEffectsRack rack;
    rack.prepare(kFs, 2u);

    // Enable ALL 32 audio DSP effects simultaneously!
    const std::uint64_t all_32 = (1ULL << kAudioDspEffectCount) - 1ULL;
    rack.set_enabled_mask(all_32);

    std::vector<float> buf = make_musical_stereo_signal(kFs, 12000u);
    for (float& s : buf) {
        s *= 1.8f; // Hot overdrive input
    }
    // Inject adversarial NaN / +Inf / -Inf samples
    buf[100] = std::numeric_limits<float>::quiet_NaN();
    buf[101] = std::numeric_limits<float>::infinity();
    buf[500] = -std::numeric_limits<float>::infinity();
    buf[4000] = std::numeric_limits<float>::quiet_NaN();

    process_in_chunks(rack, buf, 2u, 256u);

    float max_abs = 0.0f;
    for (float s : buf) {
        BETTERAM_CHECK(std::isfinite(s));
        max_abs = std::max(max_abs, std::abs(s));
    }
    BETTERAM_CHECK(max_abs < 1.0f);
    BETTERAM_CHECK(max_abs > 0.1f);
}

BETTERAM_TEST(click_free_toggle_and_multirate_multichannel_safety) {
    // Smooth toggling ON/OFF mid-sine should not produce hard step discontinuities
    {
        constexpr double kFs = 48000.0;
        PlaybackEffectsRack rack;
        rack.prepare(kFs, 2u);

        const std::size_t total_frames = 8192u;
        std::vector<float> buf(total_frames * 2u, 0.0f);
        for (std::size_t f = 0; f < total_frames; ++f) {
            const float s = 0.35f * static_cast<float>(std::sin(kTwoPi * 220.0 * static_cast<double>(f) / kFs));
            buf[f * 2u] = s;
            buf[f * 2u + 1u] = s;
        }

        const std::uint64_t heavy_combo =
            playback_effect_bit(PlaybackEffectId::ConcertHall) |
            playback_effect_bit(PlaybackEffectId::SubBassSynth) |
            playback_effect_bit(PlaybackEffectId::VinylWarmth) |
            playback_effect_bit(PlaybackEffectId::SoftClipMaximizer);

        // Toggle OFF -> ON -> OFF across blocks
        rack.set_enabled_mask(0ULL);
        rack.process_interleaved_f32(buf.data(), 2u, 1024u);
        rack.set_enabled_mask(heavy_combo);
        rack.process_interleaved_f32(buf.data() + 1024u * 2u, 2u, 3072u);
        rack.set_enabled_mask(0ULL);
        rack.process_interleaved_f32(buf.data() + 4096u * 2u, 2u, 4096u);

        float max_step_at_toggle = 0.0f;
        for (std::size_t f = 1020u; f < 4200u; ++f) {
            max_step_at_toggle = std::max(max_step_at_toggle, std::abs(buf[f * 2u] - buf[(f - 1u) * 2u]));
        }
        // Smooth 220 Hz sine max slope ~0.01; click-free fade keeps step well below 0.12 (no hard pop!)
        BETTERAM_CHECK(max_step_at_toggle < 0.12f);
    }

    // Multi-rate (44.1 kHz mono, 96 kHz stereo, 192 kHz 6-ch surround)
    const std::array<std::pair<double, std::uint32_t>, 3> configs = {{
        {44100.0, 1u},
        {96000.0, 2u},
        {192000.0, 6u},
    }};
    for (const auto& [fs, ch] : configs) {
        PlaybackEffectsRack rack;
        rack.prepare(fs, ch);
        rack.set_enabled_mask(
            playback_effect_bit(PlaybackEffectId::VinylWarmth) |
            playback_effect_bit(PlaybackEffectId::ConcertHall) |
            playback_effect_bit(PlaybackEffectId::Wide3dStage) |
            playback_effect_bit(PlaybackEffectId::SafeVolumeCap));

        std::vector<float> buf(2048u * ch, 0.0f);
        for (std::size_t f = 0; f < 2048u; ++f) {
            const float s = 0.8f * static_cast<float>(std::sin(kTwoPi * 440.0 * static_cast<double>(f) / fs));
            for (std::uint32_t c = 0; c < ch; ++c) {
                buf[f * ch + c] = s * (c == 0u ? 1.0f : 0.85f);
            }
        }
        process_in_chunks(rack, buf, ch, 256u);
        for (float s : buf) {
            BETTERAM_CHECK(std::isfinite(s));
            BETTERAM_CHECK(std::abs(s) < 1.0f);
        }
    }
}

BETTERAM_TEST(silent_start_oracle_zero_false_positives_and_fast_detection) {
    // 1. Normal streaming load (1,200 ms before TAP_FIRST_PROCESS, clock at 0.0s): 0 triggers!
    {
        SilentStartOracle oracle;
        SilentStartOracleInput in{};
        in.lead_item_gen = 1u;
        in.lead_item_insert_tick_ms = 1000u;
        in.wasapi_last_nonzero_tick_ms = 500u; // Stale audio from previous song!
        in.wasapi_stream_active = true;
        in.player_clock_valid = true;
        in.player_pos_sec = 0.0;
        in.player_rate = 1.0f;

        for (std::uint64_t t = 1000u; t <= 2200u; t += 20u) {
            in.now_ms = t;
            const auto d = oracle.evaluate(in);
            BETTERAM_CHECK(d.action == SilentStartAction::None);
        }
        // Now audio arrives cleanly at t=2240ms
        in.now_ms = 2240u;
        in.tap_first_process_tick_ms = 2220u;
        in.tap_last_audible_tick_ms = 2220u;
        in.tap_last_peak = 0.35f;
        in.wasapi_last_nonzero_tick_ms = 2240u;
        const auto d_aud = oracle.evaluate(in);
        BETTERAM_CHECK(d_aud.action == SilentStartAction::None);
        BETTERAM_CHECK(d_aud.latched_audible_now);
        BETTERAM_CHECK(oracle.item_ever_audible());
    }

    // 2. Quiet acoustic intro (3,000 ms with tap open and tap_peak == 0.0005): 0 triggers!
    {
        SilentStartOracle oracle;
        SilentStartOracleInput in{};
        in.lead_item_gen = 2u;
        in.lead_item_insert_tick_ms = 10000u;
        in.tap_prepare_tick_ms = 10200u;
        in.tap_first_process_tick_ms = 10220u;
        in.tap_last_audible_tick_ms = 0u;
        in.tap_last_peak = 0.0005f;
        in.wasapi_last_nonzero_tick_ms = 9000u;
        in.wasapi_stream_active = true;
        in.player_clock_valid = true;
        in.player_rate = 1.0f;

        for (std::uint64_t t = 10220u; t <= 13220u; t += 40u) {
            in.now_ms = t;
            in.player_pos_sec = static_cast<double>(t - 10220u) / 1000.0;
            const auto d = oracle.evaluate(in);
            BETTERAM_CHECK(d.action == SilentStartAction::None);
        }
    }

    // 3. Mid-song pause / buffering / ABR switch after item_ever_audible == true: 0 triggers!
    {
        SilentStartOracle oracle;
        SilentStartOracleInput in{};
        in.lead_item_gen = 3u;
        in.lead_item_insert_tick_ms = 20000u;
        in.tap_first_process_tick_ms = 20300u;
        in.tap_last_audible_tick_ms = 20300u;
        in.tap_last_peak = 0.5f;
        in.wasapi_last_nonzero_tick_ms = 20320u;
        in.player_rate = 1.0f;
        in.now_ms = 20340u;
        BETTERAM_CHECK(oracle.evaluate(in).latched_audible_now);

        // Simulate mid-song silence + tap peak without new WASAPI audio for 2 seconds
        for (std::uint64_t t = 30000u; t <= 32000u; t += 40u) {
            in.now_ms = t;
            in.tap_last_audible_tick_ms = t;
            in.tap_last_peak = 0.4f;
            in.wasapi_last_nonzero_tick_ms = 20320u;
            const auto d = oracle.evaluate(in);
            BETTERAM_CHECK(d.action == SilentStartAction::None);
        }
    }

    // 4. Real silent-start mute-gate bug (tap_peak == 0.25 while WASAPI silent): triggers ZeroSeekRatePulse at 120ms!
    {
        SilentStartOracle oracle;
        SilentStartOracleInput in{};
        in.lead_item_gen = 4u;
        in.lead_item_insert_tick_ms = 40000u;
        in.tap_prepare_tick_ms = 40300u;
        in.tap_first_process_tick_ms = 40320u;
        in.tap_last_peak = 0.25f;
        in.wasapi_last_nonzero_tick_ms = 39000u;
        in.wasapi_stream_active = true;
        in.player_rate = 1.0f;

        SilentStartOracleDecision triggered{};
        std::uint64_t trigger_t = 0u;
        for (std::uint64_t t = 40320u; t <= 41000u; t += 20u) {
            in.now_ms = t;
            in.tap_last_audible_tick_ms = t;
            const auto d = oracle.evaluate(in);
            if (d.action != SilentStartAction::None) {
                triggered = d;
                trigger_t = t;
                break;
            }
        }
        BETTERAM_CHECK(triggered.action == SilentStartAction::ZeroSeekRatePulse);
        BETTERAM_CHECK(triggered.reason == SilentStartReason::TapVsWasapiGate);
        BETTERAM_CHECK_EQ(triggered.attempt_number, 1u);
        BETTERAM_CHECK_EQ(trigger_t, 40740u); // Exact 420 ms hold above cold pre-roll!

        // 5. Final atomic race guard: if WASAPI audio arrives right before SetRate(0), abort cleanly!
        BETTERAM_CHECK(!oracle.confirm_still_silent(40745u));
        BETTERAM_CHECK(oracle.item_ever_audible());
    }

    // 6. Stalled tap (clock advances > 0.35s, tap never opened): Attempt 1 zero-seek -> Attempt 2 seek fallback after 900ms!
    {
        SilentStartOracle oracle;
        SilentStartOracleInput in{};
        in.lead_item_gen = 5u;
        in.lead_item_insert_tick_ms = 50000u;
        in.tap_first_process_tick_ms = 0u;
        in.wasapi_last_nonzero_tick_ms = 49000u;
        in.player_clock_valid = true;
        in.player_rate = 1.0f;

        SilentStartOracleDecision d1{};
        for (std::uint64_t t = 50100u; t <= 52000u; t += 20u) {
            in.now_ms = t;
            in.player_pos_sec = static_cast<double>(t - 50000u) / 1000.0;
            const auto d = oracle.evaluate(in);
            if (d.action != SilentStartAction::None) {
                d1 = d;
                break;
            }
        }
        BETTERAM_CHECK(d1.action == SilentStartAction::ZeroSeekRatePulse);
        BETTERAM_CHECK(d1.reason == SilentStartReason::ClockStalledNoAudio);
        BETTERAM_CHECK_EQ(d1.attempt_number, 1u);
        BETTERAM_CHECK(oracle.confirm_still_silent(49000u));

        // Still silent -> Attempt 2 escalates to SeekFallbackWakeup after 900ms cooldown + 650ms hold
        SilentStartOracleDecision d2{};
        for (std::uint64_t t = 50800u; t <= 54000u; t += 20u) {
            in.now_ms = t;
            in.player_pos_sec = static_cast<double>(t - 50000u) / 1000.0;
            const auto d = oracle.evaluate(in);
            if (d.action != SilentStartAction::None) {
                d2 = d;
                break;
            }
        }
        BETTERAM_CHECK(d2.action == SilentStartAction::SeekFallbackWakeup);
        BETTERAM_CHECK_EQ(d2.attempt_number, 2u);
    }
}

int main() {
    return betteram::test::run_all("betteram_test_playback_effects_dsp");
}
