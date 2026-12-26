#include "betteram/core/custom_theme_importer.hpp"
#include "betteram/core/playback_effects_dsp.hpp"
#include "test_framework.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <numbers>
#include <string>
#include <unordered_set>
#include <vector>

namespace {

using namespace betteram::core;

constexpr double kTwoPi = 2.0 * std::numbers::pi_v<double>;

void process_in_chunks(
    PlaybackEffectsRack& rack,
    std::vector<float>& buf,
    std::uint32_t channels,
    std::size_t chunk_frames = 512u) {
    const std::size_t total_frames = buf.size() / channels;
    std::size_t done = 0;
    while (done < total_frames) {
        const std::size_t n = std::min(chunk_frames, total_frames - done);
        rack.process_interleaved_f32(buf.data() + done * channels, channels, n);
        done += n;
    }
}

// Single-frequency DFT magnitude on an extracted mono stream (exact when N*freq/fs is an integer).
double dft_tone_amplitude(const std::vector<double>& samples, double freq_hz, double fs) {
    const std::size_t n = samples.size();
    if (n == 0u) {
        return 0.0;
    }
    double re = 0.0;
    double im = 0.0;
    const double w = kTwoPi * freq_hz / fs;
    for (std::size_t i = 0; i < n; ++i) {
        const double phase = w * static_cast<double>(i);
        re += samples[i] * std::cos(phase);
        im -= samples[i] * std::sin(phase);
    }
    return (2.0 / static_cast<double>(n)) * std::sqrt(re * re + im * im);
}

double ratio_to_db(double wet_amp, double dry_amp) {
    const double r = std::max(1e-9, wet_amp) / std::max(1e-9, dry_amp);
    return 20.0 * std::log10(r);
}

double compute_rms_range(const std::vector<float>& buf, std::size_t start_sample) {
    double sum_sq = 0.0;
    std::size_t count = 0;
    for (std::size_t i = start_sample; i < buf.size(); ++i) {
        const double v = static_cast<double>(buf[i]);
        sum_sq += v * v;
        ++count;
    }
    return std::sqrt(sum_sq / static_cast<double>(std::max<std::size_t>(1u, count)));
}

// Synthetic stereo test signal:
// - 100 Hz center bass (L == R)
// - 1000 Hz center vocal (L == R)
// - 1000 Hz stereo-panned side synth (L == +s, R == -s)
std::vector<float> make_sing_test_stereo(double fs, std::size_t frames) {
    std::vector<float> buf(frames * 2u, 0.0f);
    for (std::size_t f = 0; f < frames; ++f) {
        const double t = static_cast<double>(f) / fs;
        const double bass = 0.25 * std::sin(kTwoPi * 100.0 * t);
        const double vocal = 0.25 * std::sin(kTwoPi * 1000.0 * t);
        const double side_synth = 0.25 * std::cos(kTwoPi * 1000.0 * t);
        buf[f * 2u] = static_cast<float>(bass + vocal + side_synth);
        buf[f * 2u + 1u] = static_cast<float>(bass + vocal - side_synth);
    }
    return buf;
}

struct SingBandMetrics {
    double bass_100_mid{0.0};
    double vocal_1000_mid{0.0};
    double synth_1000_side{0.0};
};

SingBandMetrics measure_sing_bands(
    const std::vector<float>& stereo,
    double fs,
    std::size_t start_frame,
    std::size_t measure_frames) {
    std::vector<double> mid(measure_frames, 0.0);
    std::vector<double> side(measure_frames, 0.0);
    for (std::size_t i = 0; i < measure_frames; ++i) {
        const std::size_t f = start_frame + i;
        const double l = static_cast<double>(stereo[f * 2u]);
        const double r = static_cast<double>(stereo[f * 2u + 1u]);
        mid[i] = 0.5 * (l + r);
        side[i] = 0.5 * (l - r);
    }
    SingBandMetrics m{};
    m.bass_100_mid = dft_tone_amplitude(mid, 100.0, fs);
    m.vocal_1000_mid = dft_tone_amplitude(mid, 1000.0, fs);
    m.synth_1000_side = dft_tone_amplitude(side, 1000.0, fs);
    return m;
}

} // namespace

// ============================================================================
// 1. BetterAM Sing: Multi-Band Karaoke Vocal Remover & Vocal Isolate DSP
// ============================================================================

BETTERAM_TEST(sing_karaoke_cuts_center_vocal_preserves_bass_and_side_synth) {
    constexpr double kFs = 48000.0;
    constexpr std::size_t kSettleFrames = 24000u;  // 0.5 s settle
    constexpr std::size_t kMeasureFrames = 24000u; // 0.5 s exact integer cycles for 100 Hz & 1000 Hz
    constexpr std::size_t kTotalFrames = kSettleFrames + kMeasureFrames;

    const std::vector<float> dry = make_sing_test_stereo(kFs, kTotalFrames);
    const SingBandMetrics dry_m = measure_sing_bands(dry, kFs, kSettleFrames, kMeasureFrames);

    PlaybackEffectsRack rack;
    rack.prepare(kFs, 2u);

    // Default Karaoke vocal level (0.15f)
    PlaybackEffectsConfig cfg{};
    cfg.sing_karaoke_enabled = true;
    cfg.sing_vocal_level = 0.15f;
    cfg.sing_vocal_isolate = false;
    rack.set_config(cfg);
    BETTERAM_CHECK(!rack.is_bypassed());

    std::vector<float> wet = dry;
    process_in_chunks(rack, wet, 2u, 512u);

    for (float s : wet) {
        BETTERAM_CHECK(std::isfinite(s));
        BETTERAM_CHECK(std::abs(s) < 1.0f);
    }

    const SingBandMetrics wet_m = measure_sing_bands(wet, kFs, kSettleFrames, kMeasureFrames);
    const double vocal_db = ratio_to_db(wet_m.vocal_1000_mid, dry_m.vocal_1000_mid);
    const double bass_db = ratio_to_db(wet_m.bass_100_mid, dry_m.bass_100_mid);
    const double side_db = ratio_to_db(wet_m.synth_1000_side, dry_m.synth_1000_side);

    // Karaoke mode cuts center 1000 Hz vocal by >= 14 dB, keeps 100 Hz bass & side synth within 2.0 dB!
    BETTERAM_CHECK(vocal_db <= -14.0);
    BETTERAM_CHECK(std::abs(bass_db) <= 2.0);
    BETTERAM_CHECK(std::abs(side_db) <= 2.0);

    // Max vocal removal (sing_vocal_level = 0.0f) should cut even deeper while keeping bass & side intact.
    rack.reset();
    cfg.sing_vocal_level = 0.0f;
    rack.set_config(cfg);
    std::vector<float> max_cut = dry;
    process_in_chunks(rack, max_cut, 2u, 512u);

    const SingBandMetrics max_m = measure_sing_bands(max_cut, kFs, kSettleFrames, kMeasureFrames);
    BETTERAM_CHECK(ratio_to_db(max_m.vocal_1000_mid, dry_m.vocal_1000_mid) <= -24.0);
    BETTERAM_CHECK(std::abs(ratio_to_db(max_m.bass_100_mid, dry_m.bass_100_mid)) <= 2.0);
    BETTERAM_CHECK(std::abs(ratio_to_db(max_m.synth_1000_side, dry_m.synth_1000_side)) <= 2.0);
}

BETTERAM_TEST(sing_vocal_isolate_keeps_center_vocal_and_cuts_side_synth) {
    constexpr double kFs = 48000.0;
    constexpr std::size_t kSettleFrames = 24000u;
    constexpr std::size_t kMeasureFrames = 24000u;
    constexpr std::size_t kTotalFrames = kSettleFrames + kMeasureFrames;

    const std::vector<float> dry = make_sing_test_stereo(kFs, kTotalFrames);
    const SingBandMetrics dry_m = measure_sing_bands(dry, kFs, kSettleFrames, kMeasureFrames);

    PlaybackEffectsRack rack;
    rack.prepare(kFs, 2u);

    PlaybackEffectsConfig cfg{};
    cfg.sing_karaoke_enabled = true;
    cfg.sing_vocal_isolate = true;
    rack.set_config(cfg);

    std::vector<float> wet = dry;
    process_in_chunks(rack, wet, 2u, 512u);

    for (float s : wet) {
        BETTERAM_CHECK(std::isfinite(s));
        BETTERAM_CHECK(std::abs(s) < 1.0f);
    }

    const SingBandMetrics wet_m = measure_sing_bands(wet, kFs, kSettleFrames, kMeasureFrames);
    const double vocal_db = ratio_to_db(wet_m.vocal_1000_mid, dry_m.vocal_1000_mid);
    const double side_db = ratio_to_db(wet_m.synth_1000_side, dry_m.synth_1000_side);
    const double bass_db = ratio_to_db(wet_m.bass_100_mid, dry_m.bass_100_mid);

    // Vocal Isolate keeps center 1000 Hz vocal strong, cuts side synth by >= 12 dB, and trims non-vocal sub-bass.
    BETTERAM_CHECK(vocal_db >= -3.0);
    BETTERAM_CHECK(side_db <= -12.0);
    BETTERAM_CHECK(bass_db <= -10.0);
}

BETTERAM_TEST(sing_multichannel_atmos_attenuates_center_and_preserves_lfe) {
    constexpr double kFs = 48000.0;
    constexpr std::uint32_t kCh = 6u; // 5.1 bed: FL, FR, FC, LFE, SL, SR
    constexpr std::size_t kSettleFrames = 24000u;
    constexpr std::size_t kMeasureFrames = 24000u;
    constexpr std::size_t kTotalFrames = kSettleFrames + kMeasureFrames;

    std::vector<float> dry(kTotalFrames * kCh, 0.0f);
    for (std::size_t f = 0; f < kTotalFrames; ++f) {
        const double t = static_cast<double>(f) / kFs;
        const float center_vox = static_cast<float>(0.30 * std::sin(kTwoPi * 1000.0 * t));
        const float lfe_sub = static_cast<float>(0.30 * std::sin(kTwoPi * 60.0 * t));
        const float surround = static_cast<float>(0.20 * std::sin(kTwoPi * 500.0 * t));
        dry[f * kCh + 0u] = center_vox * 0.5f;
        dry[f * kCh + 1u] = center_vox * 0.5f;
        dry[f * kCh + 2u] = center_vox; // ch 2 = Front Center
        dry[f * kCh + 3u] = lfe_sub;    // ch 3 = LFE (must stay 100% untouched!)
        dry[f * kCh + 4u] = surround;
        dry[f * kCh + 5u] = -surround;
    }

    PlaybackEffectsRack rack;
    rack.prepare(kFs, kCh);
    PlaybackEffectsConfig cfg{};
    cfg.sing_karaoke_enabled = true;
    cfg.sing_vocal_level = 0.15f;
    rack.set_config(cfg);

    std::vector<float> wet = dry;
    process_in_chunks(rack, wet, kCh, 512u);

    std::vector<double> dry_fc(kMeasureFrames), wet_fc(kMeasureFrames);
    double max_lfe_diff = 0.0;
    for (std::size_t i = 0; i < kMeasureFrames; ++i) {
        const std::size_t f = kSettleFrames + i;
        dry_fc[i] = dry[f * kCh + 2u];
        wet_fc[i] = wet[f * kCh + 2u];
        max_lfe_diff = std::max(max_lfe_diff, std::abs(static_cast<double>(wet[f * kCh + 3u]) - static_cast<double>(dry[f * kCh + 3u])));
    }
    const double fc_cut_db = ratio_to_db(
        dft_tone_amplitude(wet_fc, 1000.0, kFs),
        dft_tone_amplitude(dry_fc, 1000.0, kFs));

    BETTERAM_CHECK(fc_cut_db <= -14.0);
    BETTERAM_CHECK(max_lfe_diff < 1e-6);
}

// ============================================================================
// 2. ITU-R BS.1770 K-Weighted Atmos Loudness Leveler
// ============================================================================

BETTERAM_TEST(atmos_leveler_boosts_quiet_signal_and_gates_silence) {
    constexpr double kFs = 48000.0;
    constexpr std::size_t kFrames = 120000u; // 2.5 s so 400ms K-RMS + slow AGC settle cleanly

    // 1. Quiet -24 dBFS stereo 1 kHz signal -> boosted smoothly toward -14 dBFS without clipping
    {
        const float amp_minus24 = static_cast<float>(std::pow(10.0, -24.0 / 20.0)); // ~0.0631
        std::vector<float> buf(kFrames * 2u, 0.0f);
        for (std::size_t f = 0; f < kFrames; ++f) {
            const float s = amp_minus24 * static_cast<float>(std::sin(kTwoPi * 1000.0 * static_cast<double>(f) / kFs));
            buf[f * 2u] = s;
            buf[f * 2u + 1u] = s;
        }
        const double dry_rms = compute_rms_range(buf, (kFrames - 24000u) * 2u);

        PlaybackEffectsRack rack;
        rack.prepare(kFs, 2u);
        PlaybackEffectsConfig cfg{};
        cfg.atmos_leveler_enabled = true;
        rack.set_config(cfg);

        process_in_chunks(rack, buf, 2u, 512u);

        float max_peak = 0.0f;
        for (float s : buf) {
            BETTERAM_CHECK(std::isfinite(s));
            max_peak = std::max(max_peak, std::abs(s));
        }
        BETTERAM_CHECK(max_peak <= 0.95f); // strictly below -0.5 dBFS ceiling, zero clipping

        const double wet_rms = compute_rms_range(buf, (kFrames - 24000u) * 2u);
        const double boost_db = ratio_to_db(wet_rms, dry_rms);
        // -24 LUFS boosted by up to +9 dB toward -14 LUFS
        BETTERAM_CHECK(boost_db >= 7.0);
        BETTERAM_CHECK(boost_db <= 9.5);
    }

    // 2. -60 dBFS silence / noise floor must NEVER be boosted (noise gate below -48 dBFS)
    {
        const float amp_minus60 = static_cast<float>(std::pow(10.0, -60.0 / 20.0)); // 0.001
        std::vector<float> silence(96000u * 2u, 0.0f);
        for (std::size_t f = 0; f < 96000u; ++f) {
            const float s = amp_minus60 * static_cast<float>(std::sin(kTwoPi * 1000.0 * static_cast<double>(f) / kFs));
            silence[f * 2u] = s;
            silence[f * 2u + 1u] = s;
        }
        const double dry_rms = compute_rms_range(silence, 48000u * 2u);

        PlaybackEffectsRack rack;
        rack.prepare(kFs, 2u);
        PlaybackEffectsConfig cfg{};
        cfg.atmos_leveler_enabled = true;
        rack.set_config(cfg);

        process_in_chunks(rack, silence, 2u, 512u);
        const double wet_rms = compute_rms_range(silence, 48000u * 2u);
        const double delta_db = ratio_to_db(wet_rms, dry_rms);

        BETTERAM_CHECK(std::abs(delta_db) < 0.25);

        // Disable and verify clean bypass restoration
        cfg.atmos_leveler_enabled = false;
        rack.set_config(cfg);
        std::vector<float> settle(2048u * 2u, 0.0f);
        process_in_chunks(rack, settle, 2u, 256u);
        BETTERAM_CHECK(rack.is_bypassed());
    }

    // 3. Hot transient signal is soft-limited strictly at <= -0.5 dBFS (0.945f)
    {
        std::vector<float> hot(8192u * 2u, 0.0f);
        for (std::size_t f = 0; f < 8192u; ++f) {
            const float s = 1.35f * static_cast<float>(std::sin(kTwoPi * 440.0 * static_cast<double>(f) / kFs));
            hot[f * 2u] = s;
            hot[f * 2u + 1u] = s;
        }
        PlaybackEffectsRack rack;
        rack.prepare(kFs, 2u);
        PlaybackEffectsConfig cfg{};
        cfg.atmos_leveler_enabled = true;
        rack.set_config(cfg);
        process_in_chunks(rack, hot, 2u, 512u);

        float peak_settled = 0.0f;
        for (std::size_t i = 2048u * 2u; i < hot.size(); ++i) {
            BETTERAM_CHECK(std::isfinite(hot[i]));
            peak_settled = std::max(peak_settled, std::abs(hot[i]));
        }
        BETTERAM_CHECK(peak_settled <= 0.946f);
    }
}

// ============================================================================
// 3. Spicetify color.ini, Custom BetterAM JSON & CSS :root Theme Importer
// ============================================================================

BETTERAM_TEST(spicetify_color_ini_multisection_and_wcag_enforcement) {
    // Deliberately includes 6-digit hex WITHOUT '#' ([Dark]), WITH '#' ([Light]),
    // inline comments, AND intentionally unreadable low-contrast text in [Dark] (202024 on 121216)
    // to prove automatic WCAG AA (>= 4.5:1) contrast enforcement!
    constexpr const char* kSampleIni = R"(
; Sample Spicetify color.ini
[Dark]
main          = 121216
sidebar       = 0B0B0F
player        = 181820
card          = 22222C
shadow        = 000000
selected-row  = 343444
button        = 1DB954
button-active = 1ED760
text          = 202024 ; intentionally too dark to test WCAG AA auto-fix!
subtext       = 303038
accent        = 1DB954
notification  = 4687D6

[Light]
main          = #F5F4F0
sidebar       = #EAE7DF # inline comment after whitespace
player        = #FFFFFF
card          = #FFFFFF
shadow        = #C8C4BA
selected-row  = #DAD6CC
button        = #169C46
button-active = #12803A
text          = #16161A
subtext       = #545460
accent        = #12803A
notification  = #1E64C8
)";

    const auto themes = parse_spicetify_color_ini(kSampleIni, "color.ini");
    BETTERAM_CHECK_EQ(themes.size(), 2u);

    // [Dark]
    const auto& dark_theme = themes[0];
    BETTERAM_CHECK(dark_theme.ok());
    BETTERAM_CHECK_EQ(dark_theme.default_scheme, ColorScheme::Dark);
    BETTERAM_CHECK_EQ(dark_theme.format, ThemeSourceFormat::SpicetifyIni);
    BETTERAM_CHECK(dark_theme.compiled_dark != nullptr);
    BETTERAM_CHECK(dark_theme.compiled_light != nullptr);
    BETTERAM_CHECK(dark_theme.compiled_dark->all_contrast_checks_passed());
    BETTERAM_CHECK(dark_theme.compiled_light->all_contrast_checks_passed());

    const auto dark_canvas = dark_theme.compiled_dark->find("canvas");
    const auto dark_ink = dark_theme.compiled_dark->find("ink.primary");
    const auto dark_sub = dark_theme.compiled_dark->find("ink.secondary");
    const auto dark_accent = dark_theme.compiled_dark->find("accent.ink");
    const auto dark_surface = dark_theme.compiled_dark->find("surface");
    BETTERAM_CHECK(dark_canvas.has_value());
    BETTERAM_CHECK(dark_ink.has_value());
    BETTERAM_CHECK(dark_sub.has_value());
    BETTERAM_CHECK(dark_accent.has_value());
    BETTERAM_CHECK(dark_surface.has_value());

    // Original text (#202024 on #121216) had contrast ~1.13; WCAG guard MUST lift it to >= 4.5!
    BETTERAM_CHECK(contrast_ratio(dark_ink->rgba, dark_canvas->rgba) >= 4.5);
    BETTERAM_CHECK(contrast_ratio(dark_sub->rgba, dark_canvas->rgba) >= 4.5);
    BETTERAM_CHECK(contrast_ratio(dark_accent->rgba, dark_surface->rgba) >= 4.5);

    // [Light]
    const auto& light_theme = themes[1];
    BETTERAM_CHECK(light_theme.ok());
    BETTERAM_CHECK_EQ(light_theme.default_scheme, ColorScheme::Light);
    BETTERAM_CHECK(light_theme.compiled_light != nullptr);
    BETTERAM_CHECK(light_theme.compiled_light->all_contrast_checks_passed());
    BETTERAM_CHECK(light_theme.compiled_dark != nullptr);
    BETTERAM_CHECK(light_theme.compiled_dark->all_contrast_checks_passed());
    BETTERAM_CHECK(dark_theme.spec.id != light_theme.spec.id);
}

BETTERAM_TEST(custom_json_and_css_theme_parsing) {
    // 1. Custom BetterAM .json palette
    constexpr const char* kJson = R"({
        "id": "velvet-rose",
        "name": "Velvet Rose",
        "description": "Deep plum velvet with warm rose accent",
        "mode": "dark",
        "canvas": "#120D18",
        "surface": "#1C1426",
        "text": "#F6F0FA",
        "border": "#36284A",
        "accent": "#FF5C8D"
    })";
    const auto json_res = parse_custom_theme_json(kJson, "velvet-rose.json");
    BETTERAM_CHECK(json_res.ok());
    BETTERAM_CHECK_EQ(json_res.spec.id, std::string("velvet-rose"));
    BETTERAM_CHECK_EQ(json_res.spec.name, std::string("Velvet Rose"));
    BETTERAM_CHECK_EQ(json_res.default_scheme, ColorScheme::Dark);
    BETTERAM_CHECK(json_res.compiled_dark != nullptr);
    BETTERAM_CHECK(json_res.compiled_dark->all_contrast_checks_passed());
    BETTERAM_CHECK(json_res.compiled_light != nullptr);
    BETTERAM_CHECK(json_res.compiled_light->all_contrast_checks_passed());

    // 2. Simple CSS :root { --betteram-*: #hex; } file
    constexpr const char* kCss = R"(
/* Custom user stylesheet */
:root {
  --betteram-id: "arctic-mint";
  --betteram-name: "Arctic Mint";
  --betteram-mode: light;
  --betteram-canvas: #EEF6F5;
  --betteram-surface: #FFFFFF;
  --betteram-border: #C5D9D6;
  --betteram-text: #102422 !important;
  --betteram-accent: rgb(16, 128, 108);
}
)";
    const auto css_res = parse_custom_theme_css(kCss, "arctic-mint.css");
    BETTERAM_CHECK(css_res.ok());
    BETTERAM_CHECK_EQ(css_res.spec.id, std::string("arctic-mint"));
    BETTERAM_CHECK_EQ(css_res.spec.name, std::string("Arctic Mint"));
    BETTERAM_CHECK_EQ(css_res.default_scheme, ColorScheme::Light);
    BETTERAM_CHECK(css_res.compiled_light != nullptr);
    BETTERAM_CHECK(css_res.compiled_light->all_contrast_checks_passed());
    BETTERAM_CHECK(css_res.compiled_dark != nullptr);
    BETTERAM_CHECK(css_res.compiled_dark->all_contrast_checks_passed());

    // 3. Invalid JSON must return error cleanly without throwing
    const auto bad_json = parse_custom_theme_json("{ not valid json", "broken.json");
    BETTERAM_CHECK(!bad_json.ok());
    BETTERAM_CHECK(!bad_json.errors.empty());
}

BETTERAM_TEST(user_theme_dir_import_and_starter_template) {
    namespace fs = std::filesystem;
    const fs::path tmp_root = fs::temp_directory_path() / "betteram_test_sing_importer_dir";
    const fs::path src_dir = tmp_root / "incoming";
    const fs::path themes_dir = tmp_root / "themes";

    std::error_code ec;
    fs::remove_all(tmp_root, ec);
    fs::create_directories(src_dir, ec);

    // 1. One-click starter template creation
    const auto starter = write_starter_template(themes_dir);
    BETTERAM_CHECK(starter.ok);
    BETTERAM_CHECK(fs::exists(starter.created_path, ec));
    BETTERAM_CHECK(starter.preview.ok());
    BETTERAM_CHECK(starter.preview.compiled_dark != nullptr);
    BETTERAM_CHECK(starter.preview.compiled_dark->all_contrast_checks_passed());

    // 2. Import a Spicetify color.ini file + a CSS file into themes_dir
    const fs::path ini_src = src_dir / "color.ini";
    {
        std::ofstream ofs(ini_src, std::ios::binary);
        ofs << "[Night]\nmain = 101218\nsidebar = 181C26\ntext = E8EDF8\naccent = 58A6FF\n";
        ofs << "[Day]\nmain = F4F6FA\nsidebar = E8ECF2\ntext = 141820\naccent = 0969DA\n";
    }
    const auto ini_import = import_theme_file(ini_src, themes_dir);
    BETTERAM_CHECK(ini_import.ok);
    BETTERAM_CHECK_EQ(ini_import.themes.size(), 2u);
    BETTERAM_CHECK(fs::exists(ini_import.installed_path, ec));

    const fs::path css_src = src_dir / "cyber.css";
    {
        std::ofstream ofs(css_src, std::ios::binary);
        ofs << ":root { --betteram-name: \"Cyber Pulse\"; --betteram-canvas: #090814; --betteram-accent: #00F0B5; --betteram-text: #F0F6FF; }\n";
    }
    const auto css_import = import_theme_file(css_src, themes_dir);
    BETTERAM_CHECK(css_import.ok);
    BETTERAM_CHECK_EQ(css_import.themes.size(), 1u);

    // 3. Reject a broken file before copying it into themes_dir
    const fs::path bad_src = src_dir / "invalid.json";
    {
        std::ofstream ofs(bad_src, std::ios::binary);
        ofs << "{ broken";
    }
    const auto bad_import = import_theme_file(bad_src, themes_dir);
    BETTERAM_CHECK(!bad_import.ok);
    BETTERAM_CHECK(!fs::exists(themes_dir / "invalid.json", ec));

    // 4. Load all themes from directory (starter JSON + 2 Spicetify sections + 1 CSS = 4 themes)
    const auto loaded = load_user_themes_from_dir(themes_dir);
    BETTERAM_CHECK_EQ(loaded.size(), 4u);

    std::unordered_set<std::string> ids;
    for (const auto& t : loaded) {
        BETTERAM_CHECK(t.ok());
        BETTERAM_CHECK(ids.insert(t.spec.id).second);
        BETTERAM_CHECK(t.compiled_dark != nullptr && t.compiled_dark->all_contrast_checks_passed());
        BETTERAM_CHECK(t.compiled_light != nullptr && t.compiled_light->all_contrast_checks_passed());
    }

    fs::remove_all(tmp_root, ec);
}

int main() {
    return betteram::test::run_all("betteram_test_sing_and_importer");
}
