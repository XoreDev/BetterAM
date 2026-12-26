#include "betteram/core/automix_engine.hpp"
#include "betteram/core/dj_automix_dsp.hpp"
#include "betteram/core/dsp_graph.hpp"
#include "betteram/core/flagship_themes.hpp"
#include "test_framework.hpp"

#include <chrono>
#include <cmath>
#include <cstring>
#include <iostream>
#include <numbers>
#include <vector>

using namespace betteram::core;

BETTERAM_TEST(all_flagship_themes_pass_full_matrix_wcag_audit) {
    const std::vector<Rgba8> covers = {
        {0, 0, 0, 255},
        {255, 255, 255, 255},
        {255, 245, 20, 255},
        {215, 22, 48, 255},
        {20, 230, 255, 255},
    };
    const auto themes = flagship_theme_specs();
    BETTERAM_CHECK(themes.size() >= 54U);
    BETTERAM_CHECK_EQ(flagship_theme_catalog_meta().size(), themes.size());

    std::size_t matrices_passed = 0;
    for (const auto& spec : themes) {
        BETTERAM_CHECK(spec.glass_surfaces <= 2);
        BETTERAM_CHECK(spec.glow_accents <= 2);
        for (const ColorScheme scheme : {ColorScheme::Dark, ColorScheme::Light}) {
            for (const Rgba8 px : covers) {
                const auto pal = extract_artwork_palette(std::vector<Rgba8>(64, px), scheme);
                const auto compiled = compile_theme(spec, scheme, pal, 1);
                BETTERAM_CHECK(compiled.ok());
                BETTERAM_CHECK(compiled.snapshot->all_contrast_checks_passed());
                ++matrices_passed;
            }
        }
    }
    const std::size_t expected_matrices = themes.size() * 2U * covers.size();
    BETTERAM_CHECK_EQ(matrices_passed, expected_matrices);
}

BETTERAM_TEST(camelot_wheel_and_automix_2_transition_planner) {
    BETTERAM_CHECK_EQ(evaluate_camelot_compatibility("8A", "8A"), HarmonicCompatibility::ExactMatch);
    BETTERAM_CHECK_EQ(evaluate_camelot_compatibility("8A", "9A"), HarmonicCompatibility::AdjacentEnergy);
    BETTERAM_CHECK_EQ(evaluate_camelot_compatibility("12A", "1A"), HarmonicCompatibility::AdjacentEnergy);
    BETTERAM_CHECK_EQ(evaluate_camelot_compatibility("8A", "8B"), HarmonicCompatibility::AdjacentEnergy);
    BETTERAM_CHECK_EQ(evaluate_camelot_compatibility("8A", "2B"), HarmonicCompatibility::Clash);

    // Consecutive tracks on same album -> GaplessAlbumLock
    const TrackMixMetadata alb1{"t1", "alb-dawn", 1, "Synthwave", 210.0, 122.0, "8A", 196.0, 8.0, 0.1, 0.1, false};
    const TrackMixMetadata alb2{"t2", "alb-dawn", 2, "Synthwave", 198.0, 122.0, "8A", 184.0, 6.0, 0.1, 0.1, false};
    BETTERAM_CHECK_EQ(plan_automix_transition(alb1, alb2).archetype, TransitionArchetype::GaplessAlbumLock);

    // Double-time harmonic match (70 BPM -> 140 BPM, 8A -> 9A) -> BassSwapCrossover with ~1.0 stretch
    const TrackMixMetadata t_a{"a", "alb-1", 1, "Electronic", 220.0, 70.0, "8A", 206.0, 4.0, 0.1, 0.1, false};
    const TrackMixMetadata t_b{"b", "alb-2", 4, "Electronic", 200.0, 140.0, "9A", 188.0, 8.0, 0.1, 0.1, false};
    const MixPlan harmonic_plan = plan_automix_transition(t_a, t_b);
    BETTERAM_CHECK_EQ(harmonic_plan.archetype, TransitionArchetype::BassSwapCrossover);
    BETTERAM_CHECK_NEAR(harmonic_plan.stretch_ratio, 1.0, 1e-4);

    // Live "Mix Now" snaps cleanly to next bar boundary after playback_sec = 45.0 s
    const MixPlan now_cue = plan_mix_now_cue(t_a, t_b, 45.0);
    BETTERAM_CHECK(now_cue.mix_start_sec >= 45.25);
    BETTERAM_CHECK(now_cue.mix_start_sec <= 50.0);

    // Interactive phrase scrubber produces normalized energy ribbon + Drop + AutoMix Cue markers
    const std::vector<float> loudness = {-22.0f, -18.0f, -11.0f, -8.5f, -9.0f, -16.0f, -24.0f};
    const ScrubberRibbon ribbon = build_phrase_scrubber(loudness, 32, t_a, harmonic_plan);
    BETTERAM_CHECK_EQ(ribbon.energy_bins.size(), 32U);
    BETTERAM_CHECK_EQ(ribbon.markers.size(), 2U);
    BETTERAM_CHECK(ribbon.markers[1].is_automix_cue);
}

BETTERAM_TEST(performance_benchmarks_meet_provisional_release_bars) {
    // 1. Warm theme compile latency (release bar: <16 ms = 16,000 us)
    const auto atelier = make_atelier_theme_spec();
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 100; ++i) {
        const auto c = compile_theme(atelier, (i % 2 == 0) ? ColorScheme::Dark : ColorScheme::Light, std::nullopt, static_cast<std::uint64_t>(i));
        BETTERAM_CHECK(c.ok());
    }
    const double avg_theme_us =
        static_cast<double>(std::chrono::duration_cast<std::chrono::microseconds>(
                                std::chrono::steady_clock::now() - t0)
                                .count()) /
        100.0;

    // 2. Audio DSP 512-frame buffer @ 48 kHz (period = 10.67 ms; release bar <5% = 533 us)
    RealTimeDspGraph dsp;
    dsp.prepare(48000.0);
    dsp.stage_profile(*match_profile_for_device_name("Sennheiser HD 600"));
    std::vector<float> buf(512 * 2, 0.2f);

    const auto d0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 200; ++i) {
        dsp.process_interleaved_stereo(buf.data(), 512);
    }
    const double avg_dsp_us =
        static_cast<double>(std::chrono::duration_cast<std::chrono::microseconds>(
                                std::chrono::steady_clock::now() - d0)
                                .count()) /
        200.0;

    std::cout << "[BENCH] avg_theme_compile_us=" << avg_theme_us
              << " (target <16000 us), avg_dsp_512f_us=" << avg_dsp_us
              << " (target <533 us @ 48kHz)\n";

    BETTERAM_CHECK(avg_theme_us < 16000.0);
    BETTERAM_CHECK(avg_dsp_us < 533.0);
}

BETTERAM_TEST(dj_automix_dsp_bpm_silent_bridge_and_dual_deck_overlap) {
    constexpr double kFs = 48000.0;
    constexpr std::size_t kBlock = 512;
    constexpr double kTwoPi = 2.0 * std::numbers::pi_v<double>;

    DjAutomixProcessor dj;
    dj.prepare(kFs);

    // 1. Feed 5 seconds of a 125 BPM kick-pulse + 440 Hz melody track (Track A)
    //    125 BPM -> beat period = 0.48 s -> 23,040 frames/beat
    std::vector<float> buf(kBlock * 2, 0.0f);
    std::size_t sample_cursor = 0;
    const std::size_t total_a_blocks = static_cast<std::size_t>(5.0 * kFs / kBlock);
    for (std::size_t b = 0; b < total_a_blocks; ++b) {
        for (std::size_t i = 0; i < kBlock; ++i) {
            const double t = static_cast<double>(sample_cursor) / kFs;
            const double beat_pos = std::fmod(t, 0.48);
            const double kick_env = std::exp(-beat_pos * 28.0);
            const double kick = kick_env * std::sin(kTwoPi * 75.0 * beat_pos) * 0.65;
            const double synth = std::sin(kTwoPi * 440.0 * t) * 0.25;
            const float s = static_cast<float>(kick + synth);
            buf[2 * i] = s;
            buf[2 * i + 1] = s;
            ++sample_cursor;
        }
        dj.process_interleaved_stereo(buf.data(), kBlock, true, false);
    }

    const auto tel_a = dj.telemetry();
    BETTERAM_CHECK_EQ(tel_a.phase, DjMixPhase::Idle);
    BETTERAM_CHECK(tel_a.estimated_bpm >= 120.0f && tel_a.estimated_bpm <= 130.0f);

    // 2. Run 1.2s forward Pre-Mix Reverb/Echo Bloom, then hand off into HoldingForTrackB and feed 400 ms SILENT gap!
    dj.begin_prebloom(4.0f, DjMixStyle::BassSwap);
    BETTERAM_CHECK_EQ(dj.telemetry().phase, DjMixPhase::PreBloom);
    const std::size_t pb_blocks = static_cast<std::size_t>(1.2 * kFs / kBlock);
    for (std::size_t b = 0; b < pb_blocks; ++b) {
        for (std::size_t i = 0; i < kBlock; ++i) {
            const double t = static_cast<double>(sample_cursor) / kFs;
            const double beat_pos = std::fmod(t, 0.48);
            const double kick = std::exp(-beat_pos * 28.0) * std::sin(kTwoPi * 75.0 * beat_pos) * 0.65;
            const double synth = std::sin(kTwoPi * 440.0 * t) * 0.25;
            const float s = static_cast<float>(kick + synth);
            buf[2 * i] = s;
            buf[2 * i + 1] = s;
            ++sample_cursor;
        }
        dj.process_interleaved_stereo(buf.data(), kBlock, true, false);
    }

    dj.begin_transition(4.0f, DjMixStyle::BassSwap);
    BETTERAM_CHECK(dj.is_mixing());
    BETTERAM_CHECK_EQ(dj.telemetry().phase, DjMixPhase::HoldingForTrackB);

    double silent_gap_sq = 0.0;
    const std::size_t gap_blocks = static_cast<std::size_t>(0.40 * kFs / kBlock);
    for (std::size_t b = 0; b < gap_blocks; ++b) {
        std::fill(buf.begin(), buf.end(), 0.0f);
        dj.process_interleaved_stereo(buf.data(), kBlock, true, true);
        for (float v : buf) {
            BETTERAM_CHECK(std::isfinite(v));
            BETTERAM_CHECK(std::abs(v) <= 1.0f);
            silent_gap_sq += static_cast<double>(v) * v;
        }
    }
    const double gap_rms = std::sqrt(silent_gap_sq / static_cast<double>(gap_blocks * kBlock * 2));
    BETTERAM_CHECK(gap_rms > 0.12); // Deck A bridged the silence gap with real continuous music!

    // 3. Signal Track B arrived & feed 4.5s of loud Track B (90 Hz bass + 1200 Hz lead)
    dj.notify_track_b_ready();
    bool saw_simultaneous_dual_deck = false;
    const std::size_t blend_blocks = static_cast<std::size_t>(4.5 * kFs / kBlock);
    for (std::size_t b = 0; b < blend_blocks; ++b) {
        for (std::size_t i = 0; i < kBlock; ++i) {
            const double t = static_cast<double>(b * kBlock + i) / kFs;
            const float s = static_cast<float>(0.55 * std::sin(kTwoPi * 90.0 * t) + 0.35 * std::sin(kTwoPi * 1200.0 * t));
            buf[2 * i] = s;
            buf[2 * i + 1] = s;
        }
        dj.process_interleaved_stereo(buf.data(), kBlock, true, false);
        for (float v : buf) {
            BETTERAM_CHECK(std::isfinite(v));
            BETTERAM_CHECK(std::abs(v) <= 1.0f); // Soft limiter prevents clipping even with 2 hot tracks!
        }
        const auto tel = dj.telemetry();
        if (tel.phase == DjMixPhase::Blending && tel.progress > 0.20f && tel.progress < 0.75f &&
            tel.deck_a_level > 0.05f && tel.deck_b_level > 0.05f) {
            saw_simultaneous_dual_deck = true;
        }
    }
    BETTERAM_CHECK(saw_simultaneous_dual_deck);
    BETTERAM_CHECK_EQ(dj.telemetry().phase, DjMixPhase::Idle);

    // 4. Verify 192 kHz high-sample-rate prepare & echo-wash transition (matches hi-res Windows audio hardware!)
    DjAutomixProcessor dj_hi;
    dj_hi.prepare(192000.0);
    std::vector<float> hi_buf(2048 * 2, 0.25f);
    for (int i = 0; i < 160; ++i) {
        dj_hi.process_interleaved_stereo(hi_buf.data(), 2048, true, false);
    }
    dj_hi.begin_transition(3.0f, DjMixStyle::EchoWash);
    dj_hi.notify_track_b_ready();
    for (int i = 0; i < 320; ++i) {
        std::fill(hi_buf.begin(), hi_buf.end(), 0.3f);
        dj_hi.process_interleaved_stereo(hi_buf.data(), 2048, true, false);
        BETTERAM_CHECK(std::isfinite(hi_buf[0]));
        BETTERAM_CHECK(std::abs(hi_buf[0]) <= 1.0f);
    }
    BETTERAM_CHECK_EQ(dj_hi.telemetry().phase, DjMixPhase::Idle);

    // 5. Verify Smart Tempo Ratio (half/double-time aware + clamp)
    BETTERAM_CHECK_NEAR(compute_smart_tempo_ratio(70.0, 140.0, 0.16), 1.0, 1e-4);
    BETTERAM_CHECK_NEAR(compute_smart_tempo_ratio(120.0, 132.0, 0.16), 1.10, 1e-4);
    BETTERAM_CHECK_NEAR(compute_smart_tempo_ratio(100.0, 130.0, 0.16), 1.16, 1e-4);
    BETTERAM_CHECK_NEAR(compute_smart_tempo_ratio(100.0, 145.0, 0.16), 0.84, 1e-4); // Half-time 72.5 BPM is closer than +45%!

    // 6. Verify Chromagram Key Detection (A minor triad: A3=220Hz, C4=261.63Hz, E4=329.63Hz -> 8A / 8B relative)
    //    AND Adaptive Mid-Side Anti-Vocal-Clash Ducking when Track B has strong center vocals!
    DjAutomixProcessor dj_smart;
    dj_smart.prepare(kFs);
    std::size_t cur = 0;
    for (int b = 0; b < 500; ++b) {
        for (std::size_t i = 0; i < kBlock; ++i) {
            const double t = static_cast<double>(cur++) / kFs;
            const double beat_pos = std::fmod(t, 0.50); // 120 BPM
            const double kick = std::exp(-beat_pos * 28.0) * std::sin(kTwoPi * 72.0 * beat_pos) * 0.45;
            const double triad = 0.20 * std::sin(kTwoPi * 220.0 * t) +
                                 0.18 * std::sin(kTwoPi * 261.63 * t) +
                                 0.18 * std::sin(kTwoPi * 329.63 * t);
            const float s = static_cast<float>(kick + triad);
            buf[2 * i] = s;
            buf[2 * i + 1] = s;
        }
        dj_smart.process_interleaved_stereo(buf.data(), kBlock, true, false);
    }
    const auto key_tel = dj_smart.telemetry();
    BETTERAM_CHECK(key_tel.key.confidence > 0.25f);
    // Relative major/minor of A minor (8A) / C major (8B) share exact pitch set {A,C,E} -> Camelot number 8!
    BETTERAM_CHECK_EQ(key_tel.key.camelot_number, 8);

    // Trigger SmartAuto blend and feed Track B with loud center-channel vocals (1100 Hz mono)
    dj_smart.begin_transition(4.0f, DjMixStyle::SmartAuto);
    dj_smart.notify_track_b_ready();
    bool saw_vocal_duck = false;
    for (int b = 0; b < 420; ++b) {
        for (std::size_t i = 0; i < kBlock; ++i) {
            const double t = static_cast<double>(b * kBlock + i) / kFs;
            const float voc = static_cast<float>(0.60 * std::sin(kTwoPi * 1100.0 * t));
            buf[2 * i] = voc;
            buf[2 * i + 1] = voc;
        }
        dj_smart.process_interleaved_stereo(buf.data(), kBlock, true, false);
        if (dj_smart.telemetry().vocal_duck_db < -2.0f) {
            saw_vocal_duck = true;
        }
    }
    BETTERAM_CHECK(saw_vocal_duck);
    BETTERAM_CHECK_EQ(dj_smart.telemetry().phase, DjMixPhase::Idle);
}

BETTERAM_TEST(dj_automix_192khz_offload_is_bit_transparent_and_fast_on_audio_thread) {
    constexpr double kFs = 192000.0;
    constexpr std::size_t kFrames10ms = 1920; // Exact 10 ms WASAPI buffer @ 192 kHz
    constexpr double kTwoPi = 2.0 * std::numbers::pi_v<double>;

    DjAutomixProcessor dj;
    dj.prepare(kFs);
    dj.set_background_analysis_offload(true);

    // 1. Verify zero-alloc RT rate reconfiguration (48 kHz <-> 192 kHz) has no 33 MB memset spike!
    const auto r0 = std::chrono::steady_clock::now();
    dj.reconfigure_sample_rate_rt(48000.0);
    dj.reconfigure_sample_rate_rt(192000.0);
    const auto reconf_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - r0).count();
    std::cout << "[BENCH] dj_reconfigure_48k_192k_us=" << reconf_us << " (target < 500 us)\n";
    BETTERAM_CHECK(reconf_us < 500);

    // 2. Feed 5 seconds (500 x 10ms blocks) of 125 BPM + A minor triad at 192 kHz with capture_enabled=false
    //    (native FigPlayerOverlap mode) and offload=true; poll background analysis every 4 blocks (40 ms).
    std::vector<float> buf(kFrames10ms * 2u, 0.0f);
    std::vector<float> orig(kFrames10ms * 2u, 0.0f);
    std::size_t sample_cursor = 0;
    std::int64_t total_audio_us = 0;
    std::int64_t max_audio_us = 0;

    for (int blk = 0; blk < 500; ++blk) {
        for (std::size_t i = 0; i < kFrames10ms; ++i) {
            const double t = static_cast<double>(sample_cursor++) / kFs;
            const double beat_pos = std::fmod(t, 0.48); // 125 BPM
            const double kick = std::exp(-beat_pos * 28.0) * std::sin(kTwoPi * 72.0 * beat_pos) * 0.55;
            const double triad = 0.20 * std::sin(kTwoPi * 220.0 * t) +
                                 0.18 * std::sin(kTwoPi * 261.63 * t) +
                                 0.18 * std::sin(kTwoPi * 329.63 * t);
            const float s = static_cast<float>(kick + triad);
            buf[2u * i] = s;
            buf[2u * i + 1u] = s;
        }
        orig = buf;

        const auto t0 = std::chrono::steady_clock::now();
        dj.process_interleaved_stereo(buf.data(), kFrames10ms, /*capture_enabled=*/false, /*input_is_silent=*/false, /*analysis_enabled=*/true);
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - t0).count();
        total_audio_us += us;
        if (us > max_audio_us) max_audio_us = us;

        // Idle mode MUST be 100% bit-exact read-only!
        BETTERAM_CHECK_EQ(std::memcmp(buf.data(), orig.data(), buf.size() * sizeof(float)), 0);

        if ((blk & 3) == 3) {
            dj.poll_background_analysis();
        }
    }
    dj.poll_background_analysis();

    const double avg_audio_us = static_cast<double>(total_audio_us) / 500.0;
    std::cout << "[BENCH] dj_192khz_offload_audio_thread avg_us=" << avg_audio_us
              << " max_us=" << max_audio_us << " (budget < 200 us avg)\n";
    BETTERAM_CHECK(avg_audio_us < 200.0);

    // 3. Background worker accurately detected 125 BPM & Camelot 8 (A minor)!
    const auto tel = dj.telemetry();
    BETTERAM_CHECK_EQ(tel.phase, DjMixPhase::Idle);
    BETTERAM_CHECK(tel.estimated_bpm >= 120.0f && tel.estimated_bpm <= 130.0f);
    BETTERAM_CHECK(tel.key.confidence > 0.25f);
    BETTERAM_CHECK_EQ(tel.key.camelot_number, 8);
}

int main() {
    return betteram::test::run_all("betteram_test_ticket6_automix_and_cli");
}
