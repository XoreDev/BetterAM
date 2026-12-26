#include "betteram/core/oklch.hpp"
#include "test_framework.hpp"

#include <cstdint>
#include <random>
#include <vector>

using namespace betteram::core;

BETTERAM_TEST(srgb_oklch_round_trip) {
    const std::vector<Rgba8> samples = {
        {0, 0, 0, 255},
        {255, 255, 255, 255},
        {250, 35, 59, 255},
        {246, 243, 236, 255},
        {23, 22, 20, 255},
        {34, 139, 94, 255},
        {64, 128, 220, 255},
        {180, 140, 42, 200},
    };
    for (const Rgba8 c : samples) {
        const Oklch lch = rgba8_to_oklch(c);
        const Rgba8 back = oklch_to_rgba8(lch);
        BETTERAM_CHECK(std::abs(int(c.r) - int(back.r)) <= 1);
        BETTERAM_CHECK(std::abs(int(c.g) - int(back.g)) <= 1);
        BETTERAM_CHECK(std::abs(int(c.b) - int(back.b)) <= 1);
        BETTERAM_CHECK_EQ(c.a, back.a);
    }
}

BETTERAM_TEST(wcag_reference_ratios) {
    const Rgba8 black{0, 0, 0, 255};
    const Rgba8 white{255, 255, 255, 255};
    BETTERAM_CHECK_NEAR(contrast_ratio(black, white), 21.0, 1e-4);
    BETTERAM_CHECK_NEAR(contrast_ratio(white, white), 1.0, 1e-6);

    // Paper-light archival background (#F6F3EC) with deep charcoal ink (#171614) must pass WCAG AAA (7:1).
    const auto bg = parse_hex_rgba("#F6F3EC");
    const auto ink = parse_hex_rgba("#171614");
    BETTERAM_CHECK(bg.has_value() && ink.has_value());
    BETTERAM_CHECK(contrast_ratio(*ink, *bg) > 15.0);
}

BETTERAM_TEST(ensure_contrast_property_10000_random_oklch_pairs) {
    std::mt19937_64 rng(0xCADE1CE2026ULL);
    std::uniform_real_distribution<double> dist_l(0.0, 1.0);
    std::uniform_real_distribution<double> dist_c(0.0, 0.35);
    std::uniform_real_distribution<double> dist_h(0.0, 360.0);

    for (int i = 0; i < 10000; ++i) {
        const Oklch fg{dist_l(rng), dist_c(rng), dist_h(rng), 1.0};
        const Oklch bg{dist_l(rng), dist_c(rng), dist_h(rng), 1.0};

        const Oklch solved = ensure_contrast(fg, bg, 4.5);
        const double ratio = contrast_ratio(oklch_to_rgba8(solved), oklch_to_rgba8(bg));
        BETTERAM_CHECK(ratio >= 4.5 - 1e-9);
    }
}

BETTERAM_TEST(ensure_contrast_fixes_pale_beige_on_beige) {
    // Reproduces the classic light-paper low-contrast artist subtitle bug and verifies mathematical repair.
    const Oklch paper_bg = rgba8_to_oklch(*parse_hex_rgba("#F6F3EC"));
    const Oklch pale_subtitle = rgba8_to_oklch(*parse_hex_rgba("#D8D2C5"));
    BETTERAM_CHECK(contrast_ratio(pale_subtitle, paper_bg) < 2.0);

    const Oklch repaired = ensure_contrast(pale_subtitle, paper_bg, 4.5);
    BETTERAM_CHECK(contrast_ratio(repaired, paper_bg) >= 4.5);
    BETTERAM_CHECK(repaired.l < pale_subtitle.l);
}

BETTERAM_TEST(artwork_palette_extraction_deterministic_and_readable) {
    std::vector<Rgba8> pixels;
    pixels.reserve(256);
    for (int i = 0; i < 180; ++i) pixels.push_back(Rgba8{18, 38, 62, 255});    // Deep slate blue cover
    for (int i = 0; i < 60; ++i) pixels.push_back(Rgba8{235, 118, 44, 255});  // Vibrant amber highlight
    for (int i = 0; i < 16; ++i) pixels.push_back(Rgba8{240, 238, 232, 255}); // Off-white text

    const ArtworkPalette dark_a = extract_artwork_palette(pixels, ColorScheme::Dark);
    const ArtworkPalette dark_b = extract_artwork_palette(pixels, ColorScheme::Dark);
    BETTERAM_CHECK_EQ(oklch_to_rgba8(dark_a.canvas), oklch_to_rgba8(dark_b.canvas));
    BETTERAM_CHECK_EQ(oklch_to_rgba8(dark_a.accent), oklch_to_rgba8(dark_b.accent));

    // Accent must pick up the warm amber hue (~30-70 deg in OKLCH), not washed-out grey.
    BETTERAM_CHECK(dark_a.accent.c >= 0.08);
    BETTERAM_CHECK(dark_a.canvas.l < 0.25);

    const ArtworkPalette light = extract_artwork_palette(pixels, ColorScheme::Light);
    BETTERAM_CHECK(light.canvas.l > 0.90);
}

BETTERAM_TEST(hex_format_and_parse) {
    const auto c = parse_hex_rgba("#1A2B3C80");
    BETTERAM_CHECK(c.has_value());
    BETTERAM_CHECK_EQ(c->r, 0x1A);
    BETTERAM_CHECK_EQ(c->g, 0x2B);
    BETTERAM_CHECK_EQ(c->b, 0x3C);
    BETTERAM_CHECK_EQ(c->a, 0x80);
    BETTERAM_CHECK_EQ(format_hex_rgb(*c), std::string("#1A2B3C"));
    BETTERAM_CHECK_EQ(format_hex_argb(*c), std::string("#801A2B3C"));
    BETTERAM_CHECK(!parse_hex_rgba("not-a-color").has_value());
}

int main() {
    return betteram::test::run_all("betteram_test_oklch");
}
