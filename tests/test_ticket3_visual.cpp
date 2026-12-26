#include "betteram/core/flagship_themes.hpp"
#include "betteram/core/lyrics_engine.hpp"
#include "betteram/core/playbar_layout.hpp"
#include "betteram/core/shader_guard.hpp"
#include "test_framework.hpp"

#ifdef _WIN32
#include "win/dcomp_surface.hpp"
#endif

#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

using namespace betteram::core;

namespace {

std::string read_file_text(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

} // namespace

BETTERAM_TEST(first_three_flagship_themes_pass_wcag_under_hostile_artwork) {
    const std::vector<Rgba8> hostile_covers = {
        {0, 0, 0, 255},       // Pure black
        {255, 255, 255, 255}, // Pure white
        {255, 245, 20, 255},  // Neon yellow
        {220, 18, 42, 255},   // Deep crimson
        {20, 240, 255, 255},  // Electric cyan
    };

    const auto themes = flagship_theme_specs();
    BETTERAM_CHECK(themes.size() >= 3U);

    for (const auto& spec : themes) {
        BETTERAM_CHECK(spec.glass_surfaces <= 2);
        BETTERAM_CHECK(spec.glow_accents <= 2);

        for (const ColorScheme scheme : {ColorScheme::Dark, ColorScheme::Light}) {
            for (const Rgba8 cover_color : hostile_covers) {
                std::vector<Rgba8> pixels(64, cover_color);
                const ArtworkPalette pal = extract_artwork_palette(pixels, scheme);
                const CompileResult res = compile_theme(spec, scheme, pal, 1);
                BETTERAM_CHECK(res.ok());
                BETTERAM_CHECK(res.snapshot->all_contrast_checks_passed());
            }
        }
    }
}

BETTERAM_TEST(adaptive_playbar_zero_overlap_and_bounded_void_across_dpi_matrix) {
    const double widths[] = {900.0, 1280.0, 1440.0, 1920.0, 2560.0, 3840.0};
    const double dpis[] = {1.0, 1.25, 1.5, 2.0};
    const PlaybarStyle styles[] = {
        PlaybarStyle::DockedBottom,
        PlaybarStyle::FloatingDock,
        PlaybarStyle::HardwareRack,
    };

    for (const double w : widths) {
        for (const double dpi : dpis) {
            for (const PlaybarStyle st : styles) {
                const PlaybarLayoutResult layout = solve_playbar_layout(PlaybarViewport{
                    .window_width_px = w,
                    .dpi_scale = dpi,
                    .style = st,
                    .show_telemetry_meter = (st == PlaybarStyle::HardwareRack),
                });
                BETTERAM_CHECK(layout.valid);
                BETTERAM_CHECK(layout.dead_void_ratio <= 0.15);
                BETTERAM_CHECK(layout.content_bottom_clearance_dip >= layout.bar_height_dip + layout.bottom_margin_dip + 12.0);
                BETTERAM_CHECK(layout.metadata_width_dip > 0.0);
            }
        }
    }
}

BETTERAM_TEST(kinetic_lyrics_spring_cjk_rtl_and_reduced_motion) {
    BETTERAM_CHECK_EQ(detect_script_behavior("Hello world"), ScriptBehavior::LatinLtr);
    BETTERAM_CHECK_EQ(detect_script_behavior("\xE5\xA4\x9C\xE3\x81\xAB\xE9\xA7\x86\xE3\x81\x91\xE3\x82\x8B"), ScriptBehavior::CjkNoWordBloom); // 夜に駆ける
    BETTERAM_CHECK_EQ(detect_script_behavior("\xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7"), ScriptBehavior::Rtl); // مرحبا

    KineticLyricsEngine eng;
    eng.load_lines({
        {0.0, 4.0, "Opening line", std::nullopt, {}},
        {4.0, 8.0, "\xE5\xA4\x9C\xE3\x81\xAB\xE9\xA7\x86\xE3\x81\x91\xE3\x82\x8B", "Racing into the night", {}},
        {8.0, 12.0, "Final chorus", std::nullopt, {}},
    });
    eng.set_config(LyricsStyleConfig{
        .focal_window_lines = 5,
        .inactive_blur_max_px = 3.5,
        .allow_cjk_word_bloom = false,
        .reduced_motion = false,
    });

    // At t = 6.0 s, line 1 (CJK) is active with word bloom disabled by default
    const auto lines = eng.evaluate(6.0, 0.016);
    BETTERAM_CHECK_EQ(lines.size(), 3U);
    BETTERAM_CHECK(lines[1].is_active);
    BETTERAM_CHECK(!lines[1].word_bloom_enabled);
    BETTERAM_CHECK_NEAR(lines[1].blur_px, 0.0, 1e-6);
    BETTERAM_CHECK(lines[0].blur_px > 0.0);
    BETTERAM_CHECK_NEAR(*eng.seek_target_for_line(2), 8.0, 1e-6);

    // Reduced motion snaps scale to 1.0 immediately
    eng.set_config(LyricsStyleConfig{.reduced_motion = true});
    const auto snapped = eng.evaluate(9.0, 0.016);
    BETTERAM_CHECK_NEAR(snapped.back().scale, 1.0, 1e-6);
}

BETTERAM_TEST(hlsl_sandbox_validator_and_real_d3dcompile_on_all_shipped_shaders) {
    // Reject unsafe shaders
    BETTERAM_CHECK(!validate_hlsl_sandbox("float4 main() : SV_TARGET { while(true){} return 0; }").allowed);
    BETTERAM_CHECK(!validate_hlsl_sandbox("#include \"secret.hlsl\"\nfloat4 main() : SV_TARGET { return 0; }").allowed);
    BETTERAM_CHECK(!validate_hlsl_sandbox("RWTexture2D<float4> uav; float4 main() : SV_TARGET { return 0; }").allowed);

    const std::filesystem::path shader_dir(BETTERAM_SOURCE_DIR "/shaders");
    for (const char* name : {"optical_glass.hlsl", "paper_grain.hlsl", "ambient_wash.hlsl"}) {
        const std::string src = read_file_text(shader_dir / name);
        const auto guard = validate_hlsl_sandbox(src);
        BETTERAM_CHECK(guard.allowed);
#ifdef _WIN32
        const auto compiled = betteram::win::compile_sandboxed_pixel_shader(src, name);
        BETTERAM_CHECK(compiled.ok);
        BETTERAM_CHECK(compiled.bytecode.size() > 64);
#endif
    }
}

int main() {
    return betteram::test::run_all("betteram_test_ticket3_visual");
}
