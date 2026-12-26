#include "betteram/core/flagship_themes.hpp"
#include "betteram/core/tokens.hpp"
#include "test_framework.hpp"

#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

using namespace betteram::core;

namespace {

bool is_valid_theme_id(const std::string& id) {
    if (id.empty() || id.front() == '-' || id.back() == '-') {
        return false;
    }
    bool prev_dash = false;
    for (const char ch : id) {
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-';
        if (!ok) {
            return false;
        }
        if (ch == '-' && prev_dash) {
            return false;
        }
        prev_dash = (ch == '-');
    }
    return true;
}

void check_ratio(
    const std::string& theme_id,
    ColorScheme scheme,
    const char* label,
    Rgba8 fg,
    Rgba8 bg,
    double min_ratio) {
    const double actual = contrast_ratio(fg, bg);
    if (actual + 1e-9 < min_ratio) {
        std::ostringstream oss;
        oss << "Theme '" << theme_id << "' (" << (scheme == ColorScheme::Dark ? "Dark" : "Light")
            << ") failed " << label << ": got " << actual << " < " << min_ratio
            << " (fg=" << format_hex_rgb(fg) << ", bg=" << format_hex_rgb(bg) << ")";
        betteram::test::fail(__FILE__, __LINE__, oss.str());
    }
}

} // namespace

BETTERAM_TEST(atelier_flagship_compiles_and_passes_all_wcag_checks) {
    const ThemeSpec atelier = make_atelier_theme_spec();

    const CompileResult light = compile_theme(atelier, ColorScheme::Light);
    BETTERAM_CHECK(light.ok());
    BETTERAM_CHECK(light.snapshot->all_contrast_checks_passed());
    BETTERAM_CHECK(light.snapshot->audit.size() == 5);

    const CompileResult dark = compile_theme(atelier, ColorScheme::Dark);
    BETTERAM_CHECK(dark.ok());
    BETTERAM_CHECK(dark.snapshot->all_contrast_checks_passed());
    BETTERAM_CHECK(dark.snapshot->audit.size() == 5);
}

BETTERAM_TEST(artwork_reactive_theme_repairs_hostile_cover_contrast) {
    ThemeSpec spec{};
    spec.id = "prism-test";
    spec.name = "Prism Test";
    spec.dials = LivelinessDials{.energy = 3, .rhythm = 2, .motion = 2};
    spec.glass_surfaces = 2;
    spec.glow_accents = 1;
    spec.dark_tokens = {
        {"canvas", TokenArtworkRef{ArtworkRole::Canvas}},
        {"accent.raw", TokenArtworkRef{ArtworkRole::Accent}},
        {"surface", TokenMix{"canvas", "accent.raw", 0.15}},
        {"ink.accent", TokenContrastGuard{"accent.raw", "surface", 4.5}},
    };
    spec.contrast_checks = {
        {"ink.accent", "surface", 4.5},
    };

    // Hostile bright yellow cover art
    std::vector<Rgba8> neon_yellow(128, Rgba8{255, 245, 20, 255});
    const ArtworkPalette pal = extract_artwork_palette(neon_yellow, ColorScheme::Dark);
    const CompileResult res = compile_theme(spec, ColorScheme::Dark, pal, 42);
    BETTERAM_CHECK(res.ok());
    BETTERAM_CHECK(res.snapshot->all_contrast_checks_passed());
    BETTERAM_CHECK_EQ(res.snapshot->revision, 42ULL);
}

BETTERAM_TEST(token_compiler_rejects_cycles_and_antislop_dose_cap_violations) {
    ThemeSpec cyclic{};
    cyclic.id = "cyclic";
    cyclic.name = "Cyclic";
    cyclic.dark_tokens = {
        {"a", TokenAlias{"b"}},
        {"b", TokenAlias{"a"}},
    };
    const CompileResult cyc_res = compile_theme(cyclic, ColorScheme::Dark);
    BETTERAM_CHECK(!cyc_res.ok());
    BETTERAM_CHECK(!cyc_res.errors.empty());

    ThemeSpec slop = make_atelier_theme_spec();
    slop.glass_surfaces = 4; // Violates max 2 glass surfaces rule
    const CompileResult slop_res = compile_theme(slop, ColorScheme::Dark);
    BETTERAM_CHECK(!slop_res.ok());
}

BETTERAM_TEST(flagship_catalog_has_at_least_54_unique_themes_and_matching_meta) {
    const std::vector<ThemeSpec> themes = flagship_theme_specs();
    const std::vector<ThemeCatalogMeta>& meta = flagship_theme_catalog_meta();

    BETTERAM_CHECK(themes.size() >= 54U);
    BETTERAM_CHECK_EQ(meta.size(), themes.size());

    std::unordered_set<std::string> seen_ids;
    std::unordered_set<std::string> seen_names;
    for (std::size_t i = 0; i < themes.size(); ++i) {
        const ThemeSpec& spec = themes[i];
        const ThemeCatalogMeta& m = meta[i];

        BETTERAM_CHECK(is_valid_theme_id(spec.id));
        BETTERAM_CHECK(!spec.name.empty());
        BETTERAM_CHECK(seen_ids.insert(spec.id).second);
        BETTERAM_CHECK(seen_names.insert(spec.name).second);
        BETTERAM_CHECK(spec.glass_surfaces <= 2);
        BETTERAM_CHECK(spec.glow_accents <= 2);

        BETTERAM_CHECK_EQ(m.id, spec.id);
        BETTERAM_CHECK(!m.group.empty());
        BETTERAM_CHECK(!m.description.empty());
        BETTERAM_CHECK(m.lcd_radius > 0.0);
        BETTERAM_CHECK(m.pane_border >= 0.0);
        BETTERAM_CHECK(find_flagship_theme_meta(spec.id) == &m);
    }

    // Verify all 16 original persisted theme IDs remain intact.
    const std::vector<std::string> required_legacy_ids = {
        "cine", "liquid-glass", "pure-oled", "catppuccin", "tokyo-night",
        "nord", "gruvbox", "dracula", "rose-pine", "solarized",
        "atelier", "rack-01", "kino", "prism", "mica-native", "studio-deck",
    };
    for (const auto& legacy_id : required_legacy_ids) {
        BETTERAM_CHECK(seen_ids.contains(legacy_id));
        BETTERAM_CHECK(find_flagship_theme_meta(legacy_id) != nullptr);
    }
    BETTERAM_CHECK(find_flagship_theme_meta("non-existent-theme") == nullptr);
}

BETTERAM_TEST(all_flagship_themes_compile_cleanly_in_dark_and_light_with_zero_contrast_failures) {
    const std::vector<ThemeSpec> themes = flagship_theme_specs();
    const std::vector<ThemeCatalogMeta>& meta = flagship_theme_catalog_meta();
    BETTERAM_CHECK_EQ(themes.size(), meta.size());

    for (std::size_t i = 0; i < themes.size(); ++i) {
        const ThemeSpec& spec = themes[i];
        const ThemeCatalogMeta& m = meta[i];

        for (const ColorScheme scheme : {ColorScheme::Dark, ColorScheme::Light}) {
            const CompileResult res = compile_theme(spec, scheme);
            BETTERAM_CHECK(res.ok());
            BETTERAM_CHECK(res.snapshot != nullptr);
            BETTERAM_CHECK(res.snapshot->all_contrast_checks_passed());
            BETTERAM_CHECK_EQ(res.snapshot->audit.size(), 5U);

            const auto canvas = res.snapshot->find("canvas");
            const auto surface = res.snapshot->find("surface");
            const auto elevated = res.snapshot->find("elevated");
            const auto hairline = res.snapshot->find("hairline");
            const auto ink_primary = res.snapshot->find("ink.primary");
            const auto ink_secondary = res.snapshot->find("ink.secondary");
            const auto ink_on_surface = res.snapshot->find("ink.on_surface");
            const auto ink_sub_on_surface = res.snapshot->find("ink.subtitle_on_surface");
            const auto accent = res.snapshot->find("accent.ink");

            BETTERAM_CHECK(canvas.has_value());
            BETTERAM_CHECK(surface.has_value());
            BETTERAM_CHECK(elevated.has_value());
            BETTERAM_CHECK(hairline.has_value());
            BETTERAM_CHECK(ink_primary.has_value());
            BETTERAM_CHECK(ink_secondary.has_value());
            BETTERAM_CHECK(ink_on_surface.has_value());
            BETTERAM_CHECK(ink_sub_on_surface.has_value());
            BETTERAM_CHECK(accent.has_value());

            // Recessed LCD themes must provide an oled.screen that stays AAA readable in BOTH schemes.
            const auto oled = res.snapshot->find("oled.screen");
            if (m.recessed_lcd) {
                BETTERAM_CHECK(oled.has_value());
            }
            if (oled.has_value()) {
                check_ratio(spec.id, scheme, "ink.primary vs oled.screen", ink_primary->rgba, oled->rgba, 7.0);
            }

            // Static palettes should naturally meet WCAG AA/AAA before guard repair so curated colors stay crisp.
            if (spec.id != "prism") {
                const auto raw_ink = res.snapshot->find("ink.primary.raw");
                const auto raw_sub = res.snapshot->find("ink.secondary.raw");
                const auto raw_accent = res.snapshot->find("accent.raw");
                BETTERAM_CHECK(raw_ink.has_value());
                BETTERAM_CHECK(raw_sub.has_value());
                BETTERAM_CHECK(raw_accent.has_value());

                check_ratio(spec.id, scheme, "raw ink.primary vs canvas", raw_ink->rgba, canvas->rgba, 7.0);
                check_ratio(spec.id, scheme, "raw ink.primary vs surface", raw_ink->rgba, surface->rgba, 7.0);
                check_ratio(spec.id, scheme, "raw ink.secondary vs canvas", raw_sub->rgba, canvas->rgba, 4.5);
                check_ratio(spec.id, scheme, "raw ink.secondary vs surface", raw_sub->rgba, surface->rgba, 4.5);
                check_ratio(spec.id, scheme, "raw accent vs surface", raw_accent->rgba, surface->rgba, 4.5);
            }
        }
    }

    // Also validate artwork-adaptive Prism under hostile cover colors in both Dark and Light.
    const ThemeSpec prism = make_prism_theme_spec();
    const std::vector<Rgba8> hostile_covers = {
        {0, 0, 0, 255},
        {255, 255, 255, 255},
        {255, 245, 20, 255},
        {220, 18, 42, 255},
        {20, 240, 255, 255},
    };
    for (const ColorScheme scheme : {ColorScheme::Dark, ColorScheme::Light}) {
        for (const Rgba8 cover : hostile_covers) {
            const ArtworkPalette pal = extract_artwork_palette(std::vector<Rgba8>(64, cover), scheme);
            const CompileResult res = compile_theme(prism, scheme, pal, 7);
            BETTERAM_CHECK(res.ok());
            BETTERAM_CHECK(res.snapshot->all_contrast_checks_passed());
        }
    }
}

BETTERAM_TEST(flagship_themes_enforce_authentic_material_and_distinct_palettes) {
    const std::vector<ThemeSpec> themes = flagship_theme_specs();
    const std::vector<ThemeCatalogMeta>& meta = flagship_theme_catalog_meta();
    BETTERAM_CHECK_EQ(themes.size(), meta.size());

    auto find_spec = [&](std::string_view id) -> const ThemeSpec& {
        for (const auto& t : themes) {
            if (t.id == id) return t;
        }
        betteram::test::fail(__FILE__, __LINE__, "Missing theme spec: " + std::string(id));
        return themes.front();
    };

    // 1. Validate core material archetype invariants across all 56 themes.
    for (const auto& m : meta) {
        BETTERAM_CHECK(m.pill_radius > 0.0);
        BETTERAM_CHECK(m.card_radius > 0.0);
        BETTERAM_CHECK(m.pill_border >= 0.0);
        if (m.group == "Editorial & Paper") {
            BETTERAM_CHECK(m.material == ThemeMaterial::EditorialPaper);
            BETTERAM_CHECK(m.pill_radius <= 8.0);
            BETTERAM_CHECK(!m.ambient_frost);
        }
    }

    const auto* carbon = find_flagship_theme_meta("carbon-stealth");
    BETTERAM_CHECK(carbon != nullptr);
    BETTERAM_CHECK(carbon->material == ThemeMaterial::StealthMatte);
    BETTERAM_CHECK(carbon->recessed_lcd);
    BETTERAM_CHECK(carbon->pill_radius <= 8.0);
    BETTERAM_CHECK(carbon->lcd_radius <= 6.0);

    const auto* lg = find_flagship_theme_meta("liquid-glass");
    BETTERAM_CHECK(lg != nullptr && lg->material == ThemeMaterial::LiquidGlass);
    BETTERAM_CHECK(lg->pill_radius >= 24.0);

    const auto* mica = find_flagship_theme_meta("mica-native");
    BETTERAM_CHECK(mica != nullptr && mica->material == ThemeMaterial::Mica);

    const auto* oled = find_flagship_theme_meta("pure-oled");
    const auto* eclipse = find_flagship_theme_meta("eclipse-gold");
    BETTERAM_CHECK(oled != nullptr && oled->material == ThemeMaterial::PureOled && oled->recessed_lcd);
    BETTERAM_CHECK(eclipse != nullptr && eclipse->material == ThemeMaterial::PureOled && eclipse->recessed_lcd);
    const Rgba8 kPureBlack{0, 0, 0, 255};
    const auto oled_dark = compile_theme(find_spec("pure-oled"), ColorScheme::Dark);
    const auto eclipse_dark = compile_theme(find_spec("eclipse-gold"), ColorScheme::Dark);
    BETTERAM_CHECK(oled_dark.ok() && oled_dark.snapshot->find("canvas")->rgba == kPureBlack);
    BETTERAM_CHECK(eclipse_dark.ok() && eclipse_dark.snapshot->find("canvas")->rgba == kPureBlack);

    for (const char* hw_id : {"rack-01", "studio-deck", "teenage-field", "braun-66", "marantz-champagne",
                              "ssl-console", "neve-cobalt", "moog-walnut", "tape-machine-78"}) {
        const auto* hm = find_flagship_theme_meta(hw_id);
        BETTERAM_CHECK(hm != nullptr);
        BETTERAM_CHECK(hm->material == ThemeMaterial::HardwareRack);
        BETTERAM_CHECK(hm->recessed_lcd);
    }

    for (const char* cyber_id : {"cyberpunk-2077", "synthwave-84"}) {
        const auto* cm = find_flagship_theme_meta(cyber_id);
        BETTERAM_CHECK(cm != nullptr);
        BETTERAM_CHECK(cm->material == ThemeMaterial::CyberHud);
        BETTERAM_CHECK(cm->recessed_lcd);
        BETTERAM_CHECK(cm->accent_secondary.a > 0);
    }

    // 2. Verify Copper Oxide uses warm weathered bronze canvas (R > B) + patina teal accent (G > R).
    const auto copper_dark = compile_theme(find_spec("copper-oxide"), ColorScheme::Dark);
    BETTERAM_CHECK(copper_dark.ok());
    const auto copper_canvas = copper_dark.snapshot->find("canvas")->rgba;
    const auto copper_accent = copper_dark.snapshot->find("accent.ink")->rgba;
    BETTERAM_CHECK(copper_canvas.r > copper_canvas.b);
    BETTERAM_CHECK(copper_accent.g > copper_accent.r);

    // 3. Verify Marantz Champagne defaults to brushed champagne-gold Light with cyan-blue tuning dial.
    const auto* marantz = find_flagship_theme_meta("marantz-champagne");
    BETTERAM_CHECK(marantz != nullptr && marantz->default_scheme == ColorScheme::Light);
    const auto marantz_light = compile_theme(find_spec("marantz-champagne"), ColorScheme::Light);
    BETTERAM_CHECK(marantz_light.ok());
    const auto marantz_canvas = marantz_light.snapshot->find("canvas")->rgba;
    BETTERAM_CHECK(marantz_canvas.r > marantz_canvas.b + 15);
}

BETTERAM_TEST(sidebar_material_washes_and_active_nav_pills_preserve_wcag_aa_across_all_56_themes) {
    const std::vector<ThemeSpec> themes = flagship_theme_specs();
    const std::vector<ThemeCatalogMeta>& meta = flagship_theme_catalog_meta();
    BETTERAM_CHECK_EQ(themes.size(), meta.size());

    auto blend_rgb = [](Rgba8 a, Rgba8 b, double t) noexcept -> Rgba8 {
        const auto ch = [t](std::uint8_t ca, std::uint8_t cb) noexcept -> std::uint8_t {
            const double v = static_cast<double>(ca) * (1.0 - t) + static_cast<double>(cb) * t;
            return static_cast<std::uint8_t>(v < 0.0 ? 0.0 : (v > 255.0 ? 255.0 : v + 0.5));
        };
        return Rgba8{ch(a.r, b.r), ch(a.g, b.g), ch(a.b, b.b), 255};
    };

    for (std::size_t i = 0; i < themes.size(); ++i) {
        const ThemeSpec& spec = themes[i];
        const ThemeCatalogMeta& m = meta[i];
        for (const ColorScheme scheme : {ColorScheme::Dark, ColorScheme::Light}) {
            const bool is_light = (scheme == ColorScheme::Light);
            const CompileResult res = compile_theme(spec, scheme);
            BETTERAM_CHECK(res.ok());
            const Rgba8 surface = res.snapshot->find("surface")->rgba;
            const Rgba8 accent = res.snapshot->find("accent.ink")->rgba;
            const Rgba8 ink = res.snapshot->find("ink.primary")->rgba;

            // Mirror the exact maximum sidebar wash fraction from LiveXamlEngine::make_sidebar_material_brush().
            double wash_t = 0.0;
            switch (m.material) {
                case ThemeMaterial::CinemaVelvet:
                case ThemeMaterial::CyberHud:     wash_t = is_light ? 0.09 : 0.14; break;
                case ThemeMaterial::Atmospheric:  wash_t = is_light ? 0.09 : 0.13; break;
                case ThemeMaterial::EditorMatte:  wash_t = is_light ? 0.05 : 0.08; break;
                default:                          wash_t = 0.0; break;
            }
            const Rgba8 washed_surface = blend_rgb(surface, accent, wash_t);
            check_ratio(spec.id, scheme, "ink.primary vs sidebar washed surface", ink, washed_surface, 4.5);

            // Mirror the exact active NavigationViewItem pill alpha from LiveXamlEngine::sidebar_nav_selected_alpha().
            double sel_alpha = is_light ? (28.0 / 255.0) : (36.0 / 255.0);
            switch (m.material) {
                case ThemeMaterial::PureOled:
                case ThemeMaterial::CyberHud:       sel_alpha = is_light ? (34.0 / 255.0) : (44.0 / 255.0); break;
                case ThemeMaterial::CinemaVelvet:
                case ThemeMaterial::Atmospheric:    sel_alpha = is_light ? (30.0 / 255.0) : (40.0 / 255.0); break;
                case ThemeMaterial::EditorialPaper: sel_alpha = is_light ? (24.0 / 255.0) : (30.0 / 255.0); break;
                default: break;
            }
            const Rgba8 active_pill_bg = blend_rgb(washed_surface, accent, sel_alpha);
            check_ratio(spec.id, scheme, "ink.primary vs sidebar active nav pill", ink, active_pill_bg, 4.5);
        }
    }
}

int main() {
    return betteram::test::run_all("betteram_test_tokens");
}
