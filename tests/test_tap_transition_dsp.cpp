#include "betteram/core/sinc_deglitcher.hpp"
#include "betteram/core/tap_transition_dsp.hpp"
#include "test_framework.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numbers>
#include <vector>

using namespace betteram::core;

namespace {

constexpr double kTwoPi = 2.0 * std::numbers::pi_v<double>;

double rms_slice(const std::vector<float>& buf, std::size_t begin, std::size_t end) {
    if (end <= begin || end > buf.size()) return 0.0;
    double sq = 0.0;
    for (std::size_t i = begin; i < end; ++i) {
        sq += static_cast<double>(buf[i]) * static_cast<double>(buf[i]);
    }
    return std::sqrt(sq / static_cast<double>(end - begin));
}

// Single-frequency DFT magnitude (Goertzel-style) for pitch / spectral verification.
double dft_mag_at(const std::vector<float>& buf, std::size_t begin, std::size_t end, double freq_hz, double sr) {
    if (end <= begin || end > buf.size()) return 0.0;
    const std::size_t n = end - begin;
    double re = 0.0;
    double im = 0.0;
    const double w = kTwoPi * freq_hz / sr;
    for (std::size_t i = 0; i < n; ++i) {
        // Hann window for crisp spectral selectivity
        const double win = 0.5 * (1.0 - std::cos(kTwoPi * static_cast<double>(i) / static_cast<double>(n)));
        const double s = static_cast<double>(buf[begin + i]) * win;
        re += s * std::cos(w * static_cast<double>(i));
        im -= s * std::sin(w * static_cast<double>(i));
    }
    // Hann window coherent gain is 0.5 -> multiply by 4.0 / N to recover exact peak sine amplitude.
    return 4.0 * std::sqrt(re * re + im * im) / static_cast<double>(n);
}

// Computes maximum 3rd-order finite difference |d3| (a super-sensitive click/discontinuity detector).
double max_abs_d3(const std::vector<float>& buf, std::size_t begin, std::size_t end) {
    if (end < begin + 4u || end > buf.size()) return 0.0;
    double m = 0.0;
    for (std::size_t i = begin + 3u; i < end; ++i) {
        const double d3 = static_cast<double>(buf[i])
            - 3.0 * static_cast<double>(buf[i - 1u])
            + 3.0 * static_cast<double>(buf[i - 2u])
            - static_cast<double>(buf[i - 3u]);
        m = std::max(m, std::abs(d3));
    }
    return m;
}

bool all_finite(const std::vector<float>& buf) {
    for (float x : buf) {
        if (!std::isfinite(x)) return false;
    }
    return true;
}

} // namespace

BETTERAM_TEST(tap_dsp_bit_exact_passthrough_all_formats_and_preroll) {
    constexpr double kSr = 48000.0;
    TapTransitionDsp dsp;
    dsp.prepare(kSr, 2u);
    BETTERAM_CHECK(!dsp.is_armed());
    BETTERAM_CHECK_EQ(dsp.role(), DeckRole::PassThrough);

    // 1. Planar f32 idle pass-through must be 100% bit-identical
    {
        std::vector<float> l(1024), r(1024);
        for (std::size_t i = 0; i < l.size(); ++i) {
            l[i] = static_cast<float>(0.42 * std::sin(kTwoPi * 317.0 * static_cast<double>(i) / kSr));
            r[i] = static_cast<float>(-0.37 * std::cos(kTwoPi * 613.0 * static_cast<double>(i) / kSr));
        }
        const auto l_orig = l;
        const auto r_orig = r;
        float* ptrs[2]{l.data(), r.data()};
        dsp.process_planar_f32(ptrs, 2u, l.size());
        BETTERAM_CHECK(l == l_orig);
        BETTERAM_CHECK(r == r_orig);
    }

    // 2. Interleaved f32 & i16 idle pass-through must be 100% bit-identical
    {
        std::vector<float> f32(2048);
        std::vector<std::int16_t> i16(2048);
        for (std::size_t i = 0; i < f32.size(); ++i) {
            f32[i] = static_cast<float>(0.25 * std::sin(0.03 * static_cast<double>(i)));
            i16[i] = static_cast<std::int16_t>((static_cast<int>(i * 73) % 40000) - 20000);
        }
        const auto f32_orig = f32;
        const auto i16_orig = i16;
        dsp.process_interleaved_f32(f32.data(), 2u, 1024u);
        dsp.process_interleaved_i16(i16.data(), 2u, 1024u);
        BETTERAM_CHECK(f32 == f32_orig);
        BETTERAM_CHECK(i16 == i16_orig);
    }

    // 3. Armed with delay_sec = 0.25s: pre-roll frames must stay 100% bit-exact zero-write
    {
        TapTransitionConfig cfg{};
        cfg.role = DeckRole::IncomingB;
        cfg.archetype = TapTransitionArchetype::BeatmatchBassSwap;
        cfg.delay_sec = 0.25;
        cfg.duration_sec = 0.50;
        dsp.arm(cfg);

        const std::size_t pre_frames = 12000u; // exact 0.25s
        const std::size_t post_frames = 4096u;
        const std::size_t total = pre_frames + 24000u + post_frames;
        std::vector<std::int16_t> pcm(total * 2u);
        for (std::size_t i = 0; i < total; ++i) {
            pcm[2u * i] = static_cast<std::int16_t>(12000.0 * std::sin(kTwoPi * 440.0 * static_cast<double>(i) / kSr));
            pcm[2u * i + 1u] = static_cast<std::int16_t>(9000.0 * std::cos(kTwoPi * 440.0 * static_cast<double>(i) / kSr));
        }
        const auto orig = pcm;

        // Process in realistic 480-frame callbacks
        for (std::size_t pos = 0; pos < total; pos += 480u) {
            const std::size_t n = std::min<std::size_t>(480u, total - pos);
            dsp.process_interleaved_i16(pcm.data() + pos * 2u, 2u, n);
        }

        // Pre-roll 0..pre_frames must be 100% bit-exact!
        for (std::size_t i = 0; i < pre_frames * 2u; ++i) {
            BETTERAM_CHECK_EQ(pcm[i], orig[i]);
        }
        // Post-completion IncomingB must auto-return to PassThrough (100% bit-exact!)
        BETTERAM_CHECK(dsp.is_done());
        BETTERAM_CHECK_EQ(dsp.role(), DeckRole::PassThrough);
        for (std::size_t i = (pre_frames + 24000u) * 2u; i < total * 2u; ++i) {
            BETTERAM_CHECK_EQ(pcm[i], orig[i]);
        }
    }
}

BETTERAM_TEST(tap_dsp_beatmatch_bass_swap_lr4_vocal_carve_and_zero_clicks) {
    constexpr double kSr = 48000.0;
    constexpr double kDur = 4.0;
    const std::size_t total = static_cast<std::size_t>(kSr * kDur);

    TapTransitionDsp dsp_a, dsp_b;
    dsp_a.prepare(kSr, 2u);
    dsp_b.prepare(kSr, 2u);

    TapTransitionConfig cfg_a{};
    cfg_a.role = DeckRole::OutgoingA;
    cfg_a.archetype = TapTransitionArchetype::BeatmatchBassSwap;
    cfg_a.duration_sec = kDur;
    cfg_a.bass_swap_point = 0.50;
    cfg_a.enable_spatial_handoff = false;
    cfg_a.enable_tempo_stretch = false;
    cfg_a.enable_harmonic_key_lock = false;

    TapTransitionConfig cfg_b = cfg_a;
    cfg_b.role = DeckRole::IncomingB;

    dsp_a.arm(cfg_a);
    dsp_b.arm(cfg_b);

    // Rich signal: 70 Hz sub-bass + 160 Hz crossover tone + 2200 Hz vocal presence tone
    std::vector<float> a_l(total), a_r(total), b_l(total), b_r(total);
    for (std::size_t i = 0; i < total; ++i) {
        const double t = static_cast<double>(i) / kSr;
        const float s = static_cast<float>(
            0.35 * std::sin(kTwoPi * 70.0 * t) +
            0.25 * std::sin(kTwoPi * 160.0 * t) +
            0.25 * std::sin(kTwoPi * 2200.0 * t));
        a_l[i] = a_r[i] = s;
        b_l[i] = b_r[i] = s;
    }

    for (std::size_t pos = 0; pos < total; pos += 512u) {
        const std::size_t n = std::min<std::size_t>(512u, total - pos);
        float* pa[2]{a_l.data() + pos, a_r.data() + pos};
        float* pb[2]{b_l.data() + pos, b_r.data() + pos};
        dsp_a.process_planar_f32(pa, 2u, n);
        dsp_b.process_planar_f32(pb, 2u, n);
    }

    BETTERAM_CHECK(dsp_a.is_done());
    BETTERAM_CHECK(dsp_b.is_done());
    BETTERAM_CHECK(all_finite(a_l));
    BETTERAM_CHECK(all_finite(b_l));

    // Before swap (p ~ 0.25): A owns 70 Hz sub-bass, B has almost no 70 Hz sub-bass!
    const std::size_t q1_start = total / 5u;
    const std::size_t q1_end = q1_start + 8192u;
    const double a_sub_early = dft_mag_at(a_l, q1_start, q1_end, 70.0, kSr);
    const double b_sub_early = dft_mag_at(b_l, q1_start, q1_end, 70.0, kSr);
    BETTERAM_CHECK(a_sub_early > 0.25);
    BETTERAM_CHECK(b_sub_early < 0.04);

    // After swap (p ~ 0.75): B owns 70 Hz sub-bass, A has dropped sub-bass cleanly!
    const std::size_t q3_start = (total * 3u) / 4u;
    const std::size_t q3_end = q3_start + 8192u;
    const double a_sub_late = dft_mag_at(a_l, q3_start, q3_end, 70.0, kSr);
    const double b_sub_late = dft_mag_at(b_l, q3_start, q3_end, 70.0, kSr);
    BETTERAM_CHECK(b_sub_late > 0.25);
    BETTERAM_CHECK(a_sub_late < 0.04);

    // Verify LR4 160 Hz bass-swap has ZERO phase notch when Deck A + Deck B are summed at blend midpoint!
    std::vector<float> sum_l(total);
    for (std::size_t i = 0; i < total; ++i) {
        sum_l[i] = a_l[i] + b_l[i];
    }
    const std::size_t swap_w = static_cast<std::size_t>(total * 0.48);
    const double sum_160_mid = dft_mag_at(sum_l, swap_w, swap_w + 8192u, 160.0, kSr);
    // At p=0.5 equal-power (cos+sin = sqrt(2)) on 0.25 amplitude -> ~0.35 peak (no phase cancellation notch!)
    BETTERAM_CHECK(sum_160_mid > 0.28);

    // Vocal-collision mid-carve at 2.2 kHz on A at p ~ 0.45: attenuated compared to pure cos(0.45*pi/2)*0.25
    const std::size_t mid_start = static_cast<std::size_t>(total * 0.44);
    const std::size_t mid_end = mid_start + 4096u;
    const double a_voc_mid = dft_mag_at(a_l, mid_start, mid_end, 2200.0, kSr);
    const double expected_unsculpted = 0.25 * std::cos(0.46 * std::numbers::pi_v<double> * 0.5);
    BETTERAM_CHECK(a_voc_mid < expected_unsculpted * 0.80); // Clear ~ -3.5 dB vocal carve!

    // Zero clicks across the entire blend (smooth waveform, no impulse spikes!)
    BETTERAM_CHECK(max_abs_d3(a_l, 256u, total - 256u) < 0.04);
    BETTERAM_CHECK(max_abs_d3(b_l, 256u, total - 256u) < 0.04);
}

BETTERAM_TEST(tap_dsp_crossover_sweep_spectral_handoff) {
    constexpr double kSr = 48000.0;
    constexpr double kDur = 3.0;
    const std::size_t total = static_cast<std::size_t>(kSr * kDur);

    TapTransitionDsp dsp_a, dsp_b;
    dsp_a.prepare(kSr, 2u);
    dsp_b.prepare(kSr, 2u);

    TapTransitionConfig cfg{};
    cfg.role = DeckRole::OutgoingA;
    cfg.archetype = TapTransitionArchetype::CrossoverSweep;
    cfg.duration_sec = kDur;
    cfg.enable_spatial_handoff = false;
    dsp_a.arm(cfg);
    cfg.role = DeckRole::IncomingB;
    dsp_b.arm(cfg);

    // 100 Hz bass + 4000 Hz treble
    std::vector<float> a_l(total), a_r(total), b_l(total), b_r(total);
    for (std::size_t i = 0; i < total; ++i) {
        const double t = static_cast<double>(i) / kSr;
        const float s = static_cast<float>(0.4 * std::sin(kTwoPi * 100.0 * t) + 0.4 * std::sin(kTwoPi * 4000.0 * t));
        a_l[i] = a_r[i] = b_l[i] = b_r[i] = s;
    }

    for (std::size_t pos = 0; pos < total; pos += 480u) {
        const std::size_t n = std::min<std::size_t>(480u, total - pos);
        float* pa[2]{a_l.data() + pos, a_r.data() + pos};
        float* pb[2]{b_l.data() + pos, b_r.data() + pos};
        dsp_a.process_planar_f32(pa, 2u, n);
        dsp_b.process_planar_f32(pb, 2u, n);
    }

    // Late in sweep (p ~ 0.72): A's 4 kHz highs are deeply swept down while 100 Hz remains much stronger than 4 kHz
    const std::size_t late = static_cast<std::size_t>(total * 0.72);
    const double a_low_late = dft_mag_at(a_l, late, late + 4096u, 100.0, kSr);
    const double a_hi_late = dft_mag_at(a_l, late, late + 4096u, 4000.0, kSr);
    BETTERAM_CHECK(a_low_late > a_hi_late * 5.0);

    // Early in sweep (p ~ 0.15): B's 100 Hz bass is blocked by HPF while 4 kHz highs are clearly passing!
    const std::size_t early = static_cast<std::size_t>(total * 0.15);
    const double b_low_early = dft_mag_at(b_l, early, early + 4096u, 100.0, kSr);
    const double b_hi_early = dft_mag_at(b_l, early, early + 4096u, 4000.0, kSr);
    BETTERAM_CHECK(b_hi_early > b_low_early * 5.0);

    // Near end (p ~ 0.90): B's 100 Hz bass has fully opened!
    const std::size_t end_w = static_cast<std::size_t>(total * 0.90);
    const double b_low_end = dft_mag_at(b_l, end_w, end_w + 4096u, 100.0, kSr);
    BETTERAM_CHECK(b_low_end > 0.30);
}

BETTERAM_TEST(tap_dsp_echo_out_throw_stereo_ping_pong_tail_rings_over_silence) {
    constexpr double kSr = 48000.0;
    constexpr double kDur = 5.0;
    const std::size_t total = static_cast<std::size_t>(kSr * kDur);

    TapTransitionDsp dsp_a;
    dsp_a.prepare(kSr, 2u);

    TapTransitionConfig cfg{};
    cfg.role = DeckRole::OutgoingA;
    cfg.archetype = TapTransitionArchetype::EchoOutThrow;
    cfg.duration_sec = kDur;
    cfg.beat_period_sec = 0.50; // 120 BPM -> 0.375s (3/4 beat) ping-pong delay
    cfg.enable_spatial_handoff = false;
    dsp_a.arm(cfg);

    // Feed a bright stereo phrase ONLY in the first 1.8s (p < 0.36), then pure silence!
    // The echo tail MUST keep ringing organically on BOTH L and R channels at p = 0.65..0.82!
    std::vector<float> a_l(total, 0.0f), a_r(total, 0.0f);
    const std::size_t phrase_end = static_cast<std::size_t>(kSr * 1.8);
    for (std::size_t i = 0; i < phrase_end; ++i) {
        const double t = static_cast<double>(i) / kSr;
        // Asymmetric L-only impulse burst so ping-pong cross-feedback MUST bounce into R!
        const double env = std::sin(std::numbers::pi_v<double> * static_cast<double>(i) / static_cast<double>(phrase_end));
        a_l[i] = static_cast<float>(0.65 * env * std::sin(kTwoPi * 880.0 * t));
        a_r[i] = 0.0f;
    }

    for (std::size_t pos = 0; pos < total; pos += 512u) {
        const std::size_t n = std::min<std::size_t>(512u, total - pos);
        float* pa[2]{a_l.data() + pos, a_r.data() + pos};
        dsp_a.process_planar_f32(pa, 2u, n);
    }

    BETTERAM_CHECK(dsp_a.is_done());
    BETTERAM_CHECK(all_finite(a_l));
    BETTERAM_CHECK(all_finite(a_r));

    // At t = 2.6..3.6s (p = 0.52..0.72, long after dry input became 0.0f!), BOTH L and R must have audible echo tail!
    const std::size_t tail_start = static_cast<std::size_t>(kSr * 2.6);
    const std::size_t tail_end = static_cast<std::size_t>(kSr * 3.6);
    const double rms_l = rms_slice(a_l, tail_start, tail_end);
    const double rms_r = rms_slice(a_r, tail_start, tail_end);
    BETTERAM_CHECK(rms_l > 0.015);
    BETTERAM_CHECK(rms_r > 0.015); // Proves true stereo ping-pong bounce from L -> R!

    // Final 10ms must settle cleanly near 0 with no click
    const double rms_end = rms_slice(a_l, total - 240u, total);
    BETTERAM_CHECK(rms_end < 0.005);
}

BETTERAM_TEST(tap_dsp_loop_roll_drop_zero_click_splices_and_rising_hpf) {
    constexpr double kSr = 48000.0;
    constexpr double kDur = 6.0;
    const std::size_t total = static_cast<std::size_t>(kSr * kDur);

    TapTransitionDsp dsp_a, dsp_b;
    dsp_a.prepare(kSr, 2u);
    dsp_b.prepare(kSr, 2u);

    TapTransitionConfig cfg{};
    cfg.role = DeckRole::OutgoingA;
    cfg.archetype = TapTransitionArchetype::LoopRollDrop;
    cfg.duration_sec = kDur;
    cfg.beat_period_sec = 0.50; // 120 BPM -> 2.0s bar -> 1s -> 0.5s -> 0.25s roll
    cfg.enable_spatial_handoff = false;
    dsp_a.arm(cfg);

    cfg.role = DeckRole::IncomingB;
    dsp_b.arm(cfg);

    // Smooth bass + mid signal (no natural discontinuities — any |d3| spike would prove a splice click!)
    std::vector<float> a_l(total), a_r(total), b_l(total), b_r(total);
    for (std::size_t i = 0; i < total; ++i) {
        const double t = static_cast<double>(i) / kSr;
        const float s = static_cast<float>(0.35 * std::sin(kTwoPi * 90.0 * t) + 0.30 * std::sin(kTwoPi * 660.0 * t));
        a_l[i] = a_r[i] = b_l[i] = b_r[i] = s;
    }

    for (std::size_t pos = 0; pos < total; pos += 480u) {
        const std::size_t n = std::min<std::size_t>(480u, total - pos);
        float* pa[2]{a_l.data() + pos, a_r.data() + pos};
        float* pb[2]{b_l.data() + pos, b_r.data() + pos};
        dsp_a.process_planar_f32(pa, 2u, n);
        dsp_b.process_planar_f32(pb, 2u, n);
    }

    BETTERAM_CHECK(dsp_a.is_done());
    BETTERAM_CHECK(dsp_b.is_done());
    BETTERAM_CHECK(all_finite(a_l));
    BETTERAM_CHECK(all_finite(b_l));

    // Verify 0 clicks across ALL 4 loop roll stages (1 -> 1/2 -> 1/4 -> 1/8 bar wraps & transitions!)
    BETTERAM_CHECK(max_abs_d3(a_l, 256u, total - 256u) < 0.05);

    // Verify rising HPF wash attenuates 90 Hz bass dramatically by p = 0.80 while keeping 660 Hz audible
    const std::size_t w80 = static_cast<std::size_t>(total * 0.80);
    const double low_80 = dft_mag_at(a_l, w80, w80 + 4096u, 90.0, kSr);
    const double mid_80 = dft_mag_at(a_l, w80, w80 + 4096u, 660.0, kSr);
    BETTERAM_CHECK(low_80 < 0.02);
    BETTERAM_CHECK(mid_80 > low_80 * 3.0);

    // Verify B stays tucked early (p = 0.30) and hits full level on the drop (p = 0.96)!
    BETTERAM_CHECK(rms_slice(b_l, static_cast<std::size_t>(total * 0.25), static_cast<std::size_t>(total * 0.35)) < 0.01);
    BETTERAM_CHECK(rms_slice(b_l, static_cast<std::size_t>(total * 0.94), total) > 0.25);
}

BETTERAM_TEST(tap_dsp_rhythmic_stab_tease_and_soft_join_bloom) {
    constexpr double kSr = 48000.0;
    constexpr double kDur = 4.0;
    const std::size_t total = static_cast<std::size_t>(kSr * kDur);

    // 1. RhythmicStabTease: verify rhythmic B modulation early and full drop late
    {
        TapTransitionDsp dsp_a, dsp_b;
        dsp_a.prepare(kSr, 2u);
        dsp_b.prepare(kSr, 2u);

        TapTransitionConfig cfg{};
        cfg.role = DeckRole::OutgoingA;
        cfg.archetype = TapTransitionArchetype::RhythmicStabTease;
        cfg.duration_sec = kDur;
        cfg.beat_period_sec = 0.50; // 120 BPM -> 1.0s 2-beat tease cycle
        cfg.enable_spatial_handoff = false;
        dsp_a.arm(cfg);
        cfg.role = DeckRole::IncomingB;
        dsp_b.arm(cfg);

        std::vector<float> a_pcm(total * 2u), b_pcm(total * 2u);
        for (std::size_t i = 0; i < total; ++i) {
            const float s = static_cast<float>(0.5 * std::sin(kTwoPi * 440.0 * static_cast<double>(i) / kSr));
            a_pcm[2u * i] = a_pcm[2u * i + 1u] = s;
            b_pcm[2u * i] = b_pcm[2u * i + 1u] = s;
        }
        dsp_a.process_interleaved_f32(a_pcm.data(), 2u, total);
        dsp_b.process_interleaved_f32(b_pcm.data(), 2u, total);

        // Extract left channel of B
        std::vector<float> b_l(total);
        for (std::size_t i = 0; i < total; ++i) b_l[i] = b_pcm[2u * i];

        // On-beat stab peak around t = 1.275s (beat_phase ~ 0.275) vs off-beat trough around t = 1.75s (beat_phase ~ 0.75)
        const double stab_peak = rms_slice(b_l, static_cast<std::size_t>(kSr * 1.20), static_cast<std::size_t>(kSr * 1.35));
        const double stab_trough = rms_slice(b_l, static_cast<std::size_t>(kSr * 1.70), static_cast<std::size_t>(kSr * 1.85));
        const double post_drop = rms_slice(b_l, static_cast<std::size_t>(kSr * 3.20), static_cast<std::size_t>(kSr * 3.60));
        BETTERAM_CHECK(stab_peak > stab_trough * 4.0);
        BETTERAM_CHECK(post_drop > 0.30);
    }

    // 2. SoftJoinBloom: loudness_jump_db = +9 dB -> initial trim + 2.8 kHz -> 20 kHz LPF opening bloom over 1.5s
    {
        TapTransitionDsp dsp_b;
        dsp_b.prepare(kSr, 2u);

        TapTransitionConfig cfg{};
        cfg.role = DeckRole::IncomingB;
        cfg.archetype = TapTransitionArchetype::SoftJoinBloom;
        cfg.duration_sec = 4.0;
        cfg.loudness_jump_db = 9.0f;
        cfg.enable_spatial_handoff = false;
        dsp_b.arm(cfg);

        std::vector<float> b_l(total), b_r(total);
        for (std::size_t i = 0; i < total; ++i) {
            const double t = static_cast<double>(i) / kSr;
            const float s = static_cast<float>(0.35 * std::sin(kTwoPi * 300.0 * t) + 0.35 * std::sin(kTwoPi * 8000.0 * t));
            b_l[i] = b_r[i] = s;
        }
        float* pb[2]{b_l.data(), b_r.data()};
        dsp_b.process_planar_f32(pb, 2u, total);

        // Early (t = 0.25s, inside 1.5s bloom): 8 kHz treble must be strongly rolled off relative to 300 Hz!
        const std::size_t t_early = static_cast<std::size_t>(kSr * 0.25);
        const double low_early = dft_mag_at(b_l, t_early, t_early + 4096u, 300.0, kSr);
        const double hi_early = dft_mag_at(b_l, t_early, t_early + 4096u, 8000.0, kSr);
        BETTERAM_CHECK(low_early > hi_early * 2.5);

        // After 1.5s bloom (t = 2.8s): 8 kHz treble has bloomed wide open matching 300 Hz!
        const std::size_t t_open = static_cast<std::size_t>(kSr * 2.8);
        const double low_open = dft_mag_at(b_l, t_open, t_open + 4096u, 300.0, kSr);
        const double hi_open = dft_mag_at(b_l, t_open, t_open + 4096u, 8000.0, kSr);
        BETTERAM_CHECK(hi_open > low_open * 0.85);
    }
}

BETTERAM_TEST(tap_dsp_mid_side_spatial_handoff_sculpts_width) {
    constexpr double kSr = 48000.0;
    constexpr double kDur = 2.0;
    const std::size_t total = static_cast<std::size_t>(kSr * kDur);

    TapTransitionDsp dsp_a, dsp_b;
    dsp_a.prepare(kSr, 2u);
    dsp_b.prepare(kSr, 2u);

    TapTransitionConfig cfg{};
    cfg.role = DeckRole::OutgoingA;
    cfg.archetype = TapTransitionArchetype::SoftJoinBloom;
    cfg.duration_sec = kDur;
    cfg.enable_spatial_handoff = true;
    dsp_a.arm(cfg);
    cfg.role = DeckRole::IncomingB;
    dsp_b.arm(cfg);

    // Pure mid = 0.4 * sin(440), pure side = 0.4 * sin(660) -> initial Side/Mid RMS ratio == 1.00
    std::vector<float> a_l(total), a_r(total), b_l(total), b_r(total);
    for (std::size_t i = 0; i < total; ++i) {
        const double t = static_cast<double>(i) / kSr;
        const double m = 0.4 * std::sin(kTwoPi * 440.0 * t);
        const double s = 0.4 * std::sin(kTwoPi * 660.0 * t);
        a_l[i] = b_l[i] = static_cast<float>(m + s);
        a_r[i] = b_r[i] = static_cast<float>(m - s);
    }
    float* pa[2]{a_l.data(), a_r.data()};
    float* pb[2]{b_l.data(), b_r.data()};
    dsp_a.process_planar_f32(pa, 2u, total);
    dsp_b.process_planar_f32(pb, 2u, total);

    auto side_mid_ratio = [](const std::vector<float>& l, const std::vector<float>& r, std::size_t a, std::size_t b) {
        double m_sq = 0.0, s_sq = 0.0;
        for (std::size_t i = a; i < b; ++i) {
            const double m = 0.5 * (l[i] + r[i]);
            const double s = 0.5 * (l[i] - r[i]);
            m_sq += m * m;
            s_sq += s * s;
        }
        return std::sqrt(s_sq / std::max(1e-12, m_sq));
    };

    // OutgoingA narrows smoothly toward 0.58 near p ~ 0.80
    const double a_width_late = side_mid_ratio(a_l, a_r, static_cast<std::size_t>(total * 0.78), static_cast<std::size_t>(total * 0.84));
    BETTERAM_CHECK(a_width_late < 0.72 && a_width_late > 0.55);

    // IncomingB opens wide (~1.12) around p ~ 0.55!
    const double b_width_mid = side_mid_ratio(b_l, b_r, static_cast<std::size_t>(total * 0.50), static_cast<std::size_t>(total * 0.60));
    BETTERAM_CHECK(b_width_mid > 1.05);
}

BETTERAM_TEST(tap_dsp_signalsmith_stretch_tempo_and_harmonic_key_lock) {
    constexpr double kSr = 48000.0;
    constexpr double kDelay = 0.35;
    constexpr double kDur = 2.0;
    const std::size_t total = static_cast<std::size_t>(kSr * (kDelay + kDur));

    // 1. Pitch-Preserving Tempo Ramp (1.00x -> 1.06x) with pre-roll: 440 Hz tone MUST remain 440 Hz!
    {
        TapTransitionDsp dsp;
        dsp.prepare(kSr, 2u);

        TapTransitionConfig cfg{};
        cfg.role = DeckRole::OutgoingA;
        cfg.archetype = TapTransitionArchetype::SoftJoinBloom;
        cfg.delay_sec = kDelay;
        cfg.duration_sec = kDur;
        cfg.target_tempo_ratio = 1.06;
        cfg.semitone_nudge = 0.0f;
        cfg.enable_tempo_stretch = true;
        cfg.enable_harmonic_key_lock = false;
        cfg.enable_spatial_handoff = false;
        dsp.arm(cfg);
        BETTERAM_CHECK(dsp.stretch_active());

        std::vector<float> l(total), r(total);
        for (std::size_t i = 0; i < total; ++i) {
            const float s = static_cast<float>(0.5 * std::sin(kTwoPi * 440.0 * static_cast<double>(i) / kSr));
            l[i] = r[i] = s;
        }
        for (std::size_t pos = 0; pos < total; pos += 480u) {
            const std::size_t n = std::min<std::size_t>(480u, total - pos);
            float* p[2]{l.data() + pos, r.data() + pos};
            dsp.process_planar_f32(p, 2u, n);
        }

        BETTERAM_CHECK(dsp.is_done());
        BETTERAM_CHECK(all_finite(l));

        // Measure pitch around midpoint of blend (p ~ 0.45): 440 Hz must dominate over 466.16 Hz (un-corrected speed pitch!)
        const std::size_t win = static_cast<std::size_t>(kSr * (kDelay + 0.80));
        const double mag_440 = dft_mag_at(l, win, win + 8192u, 440.0, kSr);
        const double mag_466 = dft_mag_at(l, win, win + 8192u, 466.16, kSr);
        BETTERAM_CHECK(mag_440 > 0.15);
        BETTERAM_CHECK(mag_440 > mag_466 * 4.0);
    }

    // 2. Innovation #1 (Harmonic Key-Lock): +1 semitone nudge shifts 440 Hz -> ~466.16 Hz!
    {
        TapTransitionDsp dsp;
        dsp.prepare(kSr, 2u);

        TapTransitionConfig cfg{};
        cfg.role = DeckRole::OutgoingA;
        cfg.archetype = TapTransitionArchetype::SoftJoinBloom;
        cfg.delay_sec = 0.0;
        cfg.duration_sec = 2.0;
        cfg.target_tempo_ratio = 1.0;
        cfg.semitone_nudge = 1.0f; // +1 semitone -> 440 * 2^(1/12) = 466.164 Hz
        cfg.enable_tempo_stretch = false;
        cfg.enable_harmonic_key_lock = true;
        cfg.enable_spatial_handoff = false;
        dsp.arm(cfg);
        BETTERAM_CHECK(dsp.stretch_active());

        const std::size_t n_frames = static_cast<std::size_t>(kSr * 2.0);
        std::vector<float> l(n_frames), r(n_frames);
        for (std::size_t i = 0; i < n_frames; ++i) {
            const float s = static_cast<float>(0.5 * std::sin(kTwoPi * 440.0 * static_cast<double>(i) / kSr));
            l[i] = r[i] = s;
        }
        for (std::size_t pos = 0; pos < n_frames; pos += 480u) {
            const std::size_t n = std::min<std::size_t>(480u, n_frames - pos);
            float* p[2]{l.data() + pos, r.data() + pos};
            dsp.process_planar_f32(p, 2u, n);
        }

        BETTERAM_CHECK(dsp.is_done());
        BETTERAM_CHECK(all_finite(l));

        // After key-lock ramp settles (p ~ 0.45..0.60): 466.16 Hz MUST dominate over original 440 Hz!
        const std::size_t win = static_cast<std::size_t>(kSr * 0.90);
        const double mag_440 = dft_mag_at(l, win, win + 8192u, 440.0, kSr);
        const double mag_466 = dft_mag_at(l, win, win + 8192u, 466.164, kSr);
        BETTERAM_CHECK(mag_466 > 0.12);
        BETTERAM_CHECK(mag_466 > mag_440 * 4.0);
    }
}

BETTERAM_TEST(tap_dsp_hires_rates_and_nan_safety) {
    // Verify 44.1 / 48 / 96 / 192 kHz prepare + process + NaN/Inf resilience!
    for (double sr : {44100.0, 48000.0, 96000.0, 192000.0}) {
        TapTransitionDsp dsp;
        dsp.prepare(sr, 2u);

        TapTransitionConfig cfg{};
        cfg.role = DeckRole::OutgoingA;
        cfg.archetype = TapTransitionArchetype::EchoOutThrow;
        cfg.duration_sec = 0.5;
        cfg.target_tempo_ratio = 0.96;
        dsp.arm(cfg);

        const std::size_t n = static_cast<std::size_t>(sr * 0.1);
        std::vector<float> pcm(n * 2u, 0.25f);
        pcm[0] = std::numeric_limits<float>::quiet_NaN();
        pcm[1] = std::numeric_limits<float>::infinity();
        pcm[10] = -std::numeric_limits<float>::infinity();

        dsp.process_interleaved_f32(pcm.data(), 2u, n);
        BETTERAM_CHECK(all_finite(pcm));
        BETTERAM_CHECK(dsp.progress() > 0.1f);
    }
}

BETTERAM_TEST(tap_dsp_dolby_atmos_12ch_7_1_4_and_loudness_trim) {
    constexpr double kSr = 48000.0;
    constexpr std::uint32_t kCh = 12u; // Dolby Atmos 7.1.4 bed: L, R, C, LFE, Ls, Rs, Lrs, Rrs, Ltf, Rtf, Ltr, Rtr
    constexpr double kDur = 3.0;
    const std::size_t total = static_cast<std::size_t>(kSr * kDur);

    // 1. 12ch BeatmatchBassSwap: verify LFE (ch 3) stays phase-coherent/cleanly faded, Signalsmith stretch stays OFF
    //    for Atmos beds, and all 12 channels are finite & fade cleanly without clicks!
    {
        TapTransitionDsp dsp_a, dsp_b;
        dsp_a.prepare(kSr, kCh);
        dsp_b.prepare(kSr, kCh);

        TapTransitionConfig cfg{};
        cfg.role = DeckRole::OutgoingA;
        cfg.archetype = TapTransitionArchetype::BeatmatchBassSwap;
        cfg.duration_sec = kDur;
        cfg.target_tempo_ratio = 1.04; // Must NOT engage Signalsmith on 12ch Atmos bed!
        cfg.is_spatial_atmos = true;
        cfg.enable_spatial_handoff = true;
        cfg.atmos_gain_trim_db = 2.0f;
        dsp_a.arm(cfg);
        BETTERAM_CHECK(!dsp_a.stretch_active());

        cfg.role = DeckRole::IncomingB;
        cfg.atmos_gain_trim_db = -6.0f; // Atmos -> Stereo attenuation ramp (-6 dB -> 0 dB)
        dsp_b.arm(cfg);
        BETTERAM_CHECK(!dsp_b.stretch_active());

        std::array<std::vector<float>, kCh> a_ch, b_ch;
        for (std::uint32_t c = 0; c < kCh; ++c) {
            a_ch[c].resize(total);
            b_ch[c].resize(total);
            const double freq = (c == 3u) ? 55.0 : (220.0 + 55.0 * static_cast<double>(c));
            for (std::size_t i = 0; i < total; ++i) {
                const float s = static_cast<float>(0.35 * std::sin(kTwoPi * freq * static_cast<double>(i) / kSr));
                a_ch[c][i] = s;
                b_ch[c][i] = s;
            }
        }

        for (std::size_t pos = 0; pos < total; pos += 480u) {
            const std::size_t n = std::min<std::size_t>(480u, total - pos);
            float* pa[kCh]{};
            float* pb[kCh]{};
            for (std::uint32_t c = 0; c < kCh; ++c) {
                pa[c] = a_ch[c].data() + pos;
                pb[c] = b_ch[c].data() + pos;
            }
            dsp_a.process_planar_f32(pa, kCh, n);
            dsp_b.process_planar_f32(pb, kCh, n);
        }

        BETTERAM_CHECK(dsp_a.is_done());
        BETTERAM_CHECK(dsp_b.is_done());
        for (std::uint32_t c = 0; c < kCh; ++c) {
            BETTERAM_CHECK(all_finite(a_ch[c]));
            BETTERAM_CHECK(all_finite(b_ch[c]));
            // OutgoingA ends cleanly near zero on every channel including height & LFE
            BETTERAM_CHECK(rms_slice(a_ch[c], total - 480u, total) < 0.01);
            // IncomingB reaches unity cleanly at end (trim_db smoothly ramped to 0 dB!)
            BETTERAM_CHECK(rms_slice(b_ch[c], total - 2400u, total) > 0.20);
            BETTERAM_CHECK(max_abs_d3(b_ch[c], 256u, total - 256u) < 0.06);
        }
        // Verify IncomingB early loudness trim actually attenuated B entry vs unity
        const double b_early_rms = rms_slice(b_ch[0], static_cast<std::size_t>(total * 0.20),
                                             static_cast<std::size_t>(total * 0.30));
        const double b_late_rms = rms_slice(b_ch[0], total - 2400u, total);
        BETTERAM_CHECK(b_early_rms < b_late_rms * 0.65);
    }

    // 2. 12ch EchoOutThrow: verify surround/height ping-pong bounce (e.g. ch 8 -> ch 9) AND dry-only LFE (ch 3)!
    {
        TapTransitionDsp dsp_a;
        dsp_a.prepare(kSr, kCh);

        TapTransitionConfig cfg{};
        cfg.role = DeckRole::OutgoingA;
        cfg.archetype = TapTransitionArchetype::EchoOutThrow;
        cfg.duration_sec = 4.0;
        cfg.beat_period_sec = 0.50;
        cfg.is_spatial_atmos = true;
        cfg.enable_spatial_handoff = false;
        dsp_a.arm(cfg);

        const std::size_t n_tot = static_cast<std::size_t>(kSr * 4.0);
        const std::size_t burst_end = static_cast<std::size_t>(kSr * 1.4);
        std::array<std::vector<float>, kCh> chs;
        for (std::uint32_t c = 0; c < kCh; ++c) {
            chs[c].assign(n_tot, 0.0f);
        }
        for (std::size_t i = 0; i < burst_end; ++i) {
            const double t = static_cast<double>(i) / kSr;
            const double env = std::sin(std::numbers::pi_v<double> * static_cast<double>(i) / static_cast<double>(burst_end));
            // Drive LFE (ch 3) and Top-Front-Left (ch 8), leaving Top-Front-Right (ch 9) silent
            chs[3][i] = static_cast<float>(0.55 * env * std::sin(kTwoPi * 55.0 * t));
            chs[8][i] = static_cast<float>(0.65 * env * std::sin(kTwoPi * 880.0 * t));
        }

        for (std::size_t pos = 0; pos < n_tot; pos += 512u) {
            const std::size_t n = std::min<std::size_t>(512u, n_tot - pos);
            float* ptrs[kCh]{};
            for (std::uint32_t c = 0; c < kCh; ++c) ptrs[c] = chs[c].data() + pos;
            dsp_a.process_planar_f32(ptrs, kCh, n);
        }

        BETTERAM_CHECK(dsp_a.is_done());
        for (std::uint32_t c = 0; c < kCh; ++c) BETTERAM_CHECK(all_finite(chs[c]));

        const std::size_t tail_s = static_cast<std::size_t>(kSr * 2.1);
        const std::size_t tail_e = static_cast<std::size_t>(kSr * 3.0);
        // Height pair (8 <-> 9) ping-pongs cleanly!
        BETTERAM_CHECK(rms_slice(chs[8], tail_s, tail_e) > 0.012);
        BETTERAM_CHECK(rms_slice(chs[9], tail_s, tail_e) > 0.012);
        // LFE (ch 3) has ZERO muddy echo tail after dry input stopped!
        BETTERAM_CHECK(rms_slice(chs[3], tail_s, tail_e) < 0.0005);
    }
}

BETTERAM_TEST(sinc_deglitcher_repairs_400hz_100hz_and_bursts_without_polynomial_overshoot) {
    constexpr std::uint32_t kSr = 192000u;
    constexpr std::uint32_t kPacket = 1920u; // 10 ms WASAPI buffer

    // 1. Clamped C1 Cubic Hermite must NEVER explode on 20 kHz high-frequency signals (unlike old quintic a0*len^2!).
    {
        PreArmSincDeglitcher dg;
        std::vector<float> pcm(kPacket * 2u, 0.0f);
        for (std::uint32_t i = 0; i < kPacket; ++i) {
            const float s = static_cast<float>(0.05 * std::sin(kTwoPi * 20000.0 * static_cast<double>(i) / kSr));
            pcm[2u * i] = s;
            pcm[2u * i + 1u] = s;
        }
        dg.clamped_hermite_repair_channel(pcm.data(), kPacket, 0u, 200, 256);
        float max_abs = 0.0f;
        for (std::uint32_t i = 200; i <= 256; ++i) {
            max_abs = std::max(max_abs, std::abs(pcm[2u * i]));
        }
        // Old quintic exploded 32.8x to ~1.5; clamped Hermite stays strictly bounded near <= 0.075!
        BETTERAM_CHECK(max_abs < 0.08f);
    }

    // 2. Clean 192 kHz music (44.1 kHz bandlimited mix) must produce ZERO false repairs!
    {
        PreArmSincDeglitcher dg;
        std::vector<float> pcm(kPacket * 2u, 0.0f);
        for (int pkt = 0; pkt < 8; ++pkt) {
            for (std::uint32_t i = 0; i < kPacket; ++i) {
                const double t = static_cast<double>(pkt * kPacket + i) / kSr;
                const float s = static_cast<float>(
                    0.35 * std::sin(kTwoPi * 80.0 * t) +
                    0.22 * std::sin(kTwoPi * 440.0 * t) +
                    0.12 * std::sin(kTwoPi * 3200.0 * t) +
                    0.06 * std::sin(kTwoPi * 11000.0 * t));
                pcm[2u * i] = s;
                pcm[2u * i + 1u] = s * 0.9f;
            }
            const std::uint32_t rep = dg.process_stereo_f32(pcm.data(), kPacket, kSr);
            BETTERAM_CHECK_EQ(rep, 0u);
        }
    }

    // 3. 100 Hz (once per 1920-sample WASAPI buffer) Resampler2 sinc hum MUST be detected and suppressed!
    {
        PreArmSincDeglitcher dg;
        std::uint32_t total_rep = 0u;
        float max_resid_d4 = 0.0f;
        for (int pkt = 0; pkt < 6; ++pkt) {
            std::vector<float> pcm(kPacket * 2u, 0.0f);
            for (std::uint32_t i = 0; i < kPacket; ++i) {
                const double t = static_cast<double>(pkt * kPacket + i) / kSr;
                float s = static_cast<float>(0.25 * std::sin(kTwoPi * 110.0 * t));
                // Inject 19 kHz windowed sinc impulse at offset 582 every 1920 samples (exact Mix #3 signature!)
                const int d = static_cast<int>(i) - 582;
                if (std::abs(d) <= 24) {
                    const double w = 0.5 * (1.0 + std::cos(std::numbers::pi_v<double> * static_cast<double>(d) / 24.0));
                    const double sinc_lobe = (d == 0) ? 1.0 : (std::sin(0.62 * static_cast<double>(d)) / (0.62 * static_cast<double>(d)));
                    s += static_cast<float>(0.018 * w * sinc_lobe);
                }
                pcm[2u * i] = s;
                pcm[2u * i + 1u] = s;
            }
            total_rep += dg.process_stereo_f32(pcm.data(), kPacket, kSr);
            if (pkt >= 2) {
                for (std::uint32_t i = 550; i < 614; ++i) {
                    const float d4 = std::abs(pcm[2u * i] - 4.0f * pcm[2u * (i - 1u)] + 6.0f * pcm[2u * (i - 2u)] -
                                              4.0f * pcm[2u * (i - 3u)] + pcm[2u * (i - 4u)]);
                    max_resid_d4 = std::max(max_resid_d4, d4);
                }
            }
        }
        BETTERAM_CHECK(total_rep >= 4u);
        BETTERAM_CHECK(max_resid_d4 < 0.0005f);
    }

    // 4. 400 Hz (4 per 1920-sample buffer) pre-arm sinc impulses MUST be repaired across all 4 quarters!
    {
        PreArmSincDeglitcher dg;
        std::vector<float> pcm(kPacket * 2u, 0.0f);
        for (std::uint32_t i = 0; i < kPacket; ++i) {
            const double t = static_cast<double>(i) / kSr;
            float s = static_cast<float>(0.30 * std::sin(kTwoPi * 220.0 * t));
            for (int q = 0; q < 4; ++q) {
                const int d = static_cast<int>(i) - (q * 480 + 200);
                if (std::abs(d) <= 20) {
                    const double w = 0.5 * (1.0 + std::cos(std::numbers::pi_v<double> * static_cast<double>(d) / 20.0));
                    const double sinc_lobe = (d == 0) ? 1.0 : (std::sin(0.65 * static_cast<double>(d)) / (0.65 * static_cast<double>(d)));
                    s += static_cast<float>(0.04 * w * sinc_lobe);
                }
            }
            pcm[2u * i] = s;
            pcm[2u * i + 1u] = s;
        }
        const std::uint32_t rep = dg.process_stereo_f32(pcm.data(), kPacket, kSr);
        BETTERAM_CHECK_EQ(rep, 4u);
    }

    // 5. Catastrophic non-periodic pre-arm Resampler2 zap (like Mix #3 dt=+0.173s) MUST be caught and smoothed!
    {
        PreArmSincDeglitcher dg;
        std::vector<float> pcm(kPacket * 2u, 0.0f);
        for (std::uint32_t i = 0; i < kPacket; ++i) {
            const double t = static_cast<double>(i) / kSr;
            const float base = static_cast<float>(0.12 * std::sin(kTwoPi * 150.0 * t));
            pcm[2u * i] = base;
            pcm[2u * i + 1u] = base;
        }
        // Inject a violent 60-sample +-0.85 alternating zap on L and 20-sample zero dropout + zap on R
        for (std::uint32_t i = 516; i < 576; ++i) {
            pcm[2u * i] = ((i % 4u) < 2u) ? 0.85f : -0.85f;
        }
        for (std::uint32_t i = 516; i < 536; ++i) {
            pcm[2u * i + 1u] = 0.0f;
        }
        for (std::uint32_t i = 536; i < 580; ++i) {
            pcm[2u * i + 1u] = ((i % 4u) < 2u) ? -0.80f : 0.80f;
        }
        const std::uint32_t rep = dg.process_stereo_f32(pcm.data(), kPacket, kSr);
        BETTERAM_CHECK(rep >= 1u);
        float zap_peak = 0.0f;
        for (std::uint32_t i = 500; i < 600; ++i) {
            zap_peak = std::max(zap_peak, std::max(std::abs(pcm[2u * i]), std::abs(pcm[2u * i + 1u])));
        }
        BETTERAM_CHECK(zap_peak < 0.25f);
    }

    // 6. NaN / +-Inf / >1.35f corruption MUST be sanitized cleanly with ZERO NaN propagation into next packet!
    {
        PreArmSincDeglitcher dg;
        std::vector<float> pkt1(kPacket * 2u, 0.0f);
        std::vector<float> pkt2(kPacket * 2u, 0.0f);
        for (std::uint32_t i = 0; i < kPacket; ++i) {
            const double t1 = static_cast<double>(i) / kSr;
            const double t2 = static_cast<double>(kPacket + i) / kSr;
            const float s1 = static_cast<float>(0.18 * std::sin(kTwoPi * 200.0 * t1));
            const float s2 = static_cast<float>(0.18 * std::sin(kTwoPi * 200.0 * t2));
            pkt1[2u * i] = s1;
            pkt1[2u * i + 1u] = s1;
            pkt2[2u * i] = s2;
            pkt2[2u * i + 1u] = s2;
        }
        // Inject NaN on R and +-50.0 Inf-like spike on L spanning 6 ms (~1152 samples) in pkt1
        for (std::uint32_t i = 520; i < 1672; ++i) {
            pkt1[2u * i] = ((i % 6u) < 3u) ? 50.0f : -50.0f;
            pkt1[2u * i + 1u] = std::numeric_limits<float>::quiet_NaN();
        }
        const std::uint32_t r1 = dg.process_stereo_f32(pkt1.data(), kPacket, kSr);
        const std::uint32_t r2 = dg.process_stereo_f32(pkt2.data(), kPacket, kSr);
        BETTERAM_CHECK(r1 >= 2u);
        BETTERAM_CHECK_EQ(r2, 0u); // Zero runaway NaN propagation into packet 2!
        BETTERAM_CHECK(all_finite(pkt1));
        BETTERAM_CHECK(all_finite(pkt2));
        float p1_max = 0.0f;
        for (float v : pkt1) p1_max = std::max(p1_max, std::abs(v));
        BETTERAM_CHECK(p1_max < 0.30f);
    }
}

BETTERAM_TEST(tap_dsp_reprepare_or_disarm_mid_fade_returns_immediately_to_bit_exact_unity) {
    constexpr double kSr = 48000.0;
    TapTransitionDsp dsp_b;
    dsp_b.prepare(kSr, 2u);

    TapTransitionConfig cfg{};
    cfg.role = DeckRole::IncomingB;
    cfg.archetype = TapTransitionArchetype::SoftJoinBloom;
    cfg.duration_sec = 7.0;
    cfg.enable_spatial_handoff = false;
    dsp_b.arm(cfg);

    // Process 1.5s into the 7.0s fade-in: output should be attenuated early
    const std::size_t chunk_n = 4800u;
    std::vector<float> l(chunk_n), r(chunk_n);
    for (std::size_t i = 0; i < chunk_n; ++i) {
        const float s = static_cast<float>(0.5 * std::sin(kTwoPi * 440.0 * static_cast<double>(i) / kSr));
        l[i] = r[i] = s;
    }
    const std::vector<float> orig_l = l;
    float* ptrs[2]{l.data(), r.data()};
    dsp_b.process_planar_f32(ptrs, 2u, chunk_n);
    BETTERAM_CHECK(dsp_b.is_armed());
    BETTERAM_CHECK(rms_slice(l, 0u, chunk_n) < rms_slice(orig_l, 0u, chunk_n) * 0.90);

    // 1. Simulate seek mid-automix via disarm(): next buffer MUST be 100% bit-exact unity (zero fade restart!)
    dsp_b.disarm();
    BETTERAM_CHECK(!dsp_b.is_armed());
    l = orig_l;
    r = orig_l;
    dsp_b.process_planar_f32(ptrs, 2u, chunk_n);
    for (std::size_t i = 0; i < chunk_n; ++i) {
        BETTERAM_CHECK_EQ(l[i], orig_l[i]);
        BETTERAM_CHECK_EQ(r[i], orig_l[i]);
    }

    // 2. Simulate CoreMedia unprepare -> prepare on seek while armed: MUST stay disarmed at unity!
    dsp_b.arm(cfg);
    BETTERAM_CHECK(dsp_b.is_armed());
    dsp_b.prepare(kSr, 2u);
    BETTERAM_CHECK(!dsp_b.is_armed());
    l = orig_l;
    r = orig_l;
    dsp_b.process_planar_f32(ptrs, 2u, chunk_n);
    for (std::size_t i = 0; i < chunk_n; ++i) {
        BETTERAM_CHECK_EQ(l[i], orig_l[i]);
        BETTERAM_CHECK_EQ(r[i], orig_l[i]);
    }
}

BETTERAM_TEST(tap_dsp_soft_disarm_smooth_recovery_no_volume_boom) {
    constexpr double kSr = 48000.0;
    TapTransitionDsp dsp_b;
    dsp_b.prepare(kSr, 2u);

    TapTransitionConfig cfg{};
    cfg.role = DeckRole::IncomingB;
    cfg.archetype = TapTransitionArchetype::SoftJoinBloom;
    cfg.duration_sec = 8.0;
    cfg.enable_spatial_handoff = false;

    // 1. Unplayed IncomingB (elapsed_frames == 0): soft_disarm() MUST disarm immediately to unity PassThrough!
    dsp_b.arm(cfg);
    dsp_b.soft_disarm(0.18);
    BETTERAM_CHECK(!dsp_b.is_armed());

    // 2. Mid-fade IncomingB (low gain early in 8s fade-in): soft_disarm() MUST ramp smoothly to 1.0 over 180 ms
    //    with zero abrupt sample-boundary jump, then automatically disarm to bit-exact PassThrough!
    dsp_b.arm(cfg);
    constexpr std::size_t kEarlyFrames = 4800u; // 100 ms into 8s fade-in (gain ~ 0.02..0.04)
    constexpr std::size_t kRampFrames = 9600u;  // 200 ms (> 180 ms recovery ramp)
    std::vector<float> full_l(kEarlyFrames + kRampFrames, 0.5f);
    std::vector<float> full_r(kEarlyFrames + kRampFrames, 0.5f);

    float* p_early[2]{full_l.data(), full_r.data()};
    dsp_b.process_planar_f32(p_early, 2u, kEarlyFrames);
    const float last_before_disarm = full_l[kEarlyFrames - 1u];
    BETTERAM_CHECK(last_before_disarm < 0.10f);

    dsp_b.soft_disarm(0.18);
    BETTERAM_CHECK(dsp_b.is_armed());

    float* p_ramp[2]{full_l.data() + kEarlyFrames, full_r.data() + kEarlyFrames};
    dsp_b.process_planar_f32(p_ramp, 2u, kRampFrames);
    BETTERAM_CHECK(!dsp_b.is_armed());

    // Verify zero abrupt step jump at the disarm boundary and throughout the recovery ramp
    float max_step = 0.0f;
    for (std::size_t i = kEarlyFrames; i < full_l.size(); ++i) {
        max_step = std::max(max_step, std::abs(full_l[i] - full_l[i - 1u]));
    }
    BETTERAM_CHECK(max_step < 0.02f);
    // Final samples after 180 ms ramp must reach exact 1.0 unity PassThrough (0.5f input -> 0.5f output)
    BETTERAM_CHECK_EQ(full_l.back(), 0.5f);
}

int main() {
    return betteram::test::run_all("betteram_test_tap_transition_dsp");
}
