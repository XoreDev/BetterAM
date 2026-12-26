#pragma once

#include "betteram/core/tokens.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace betteram::core {

// First-class physical / visual surface material archetype rendered natively by LiveXamlEngine
// and LiveExchangeUi (Window SystemBackdrop, Sidebar, Floating Pill, #LCD, Cards, and Mini Previews).
enum class ThemeMaterial : std::uint8_t {
    LiquidGlass = 0,   // Live DesktopAcrylicBackdrop, unified crystal pane, 26px refractive capsule pill
    Mica = 1,          // Native Windows 11 MicaBackdrop (BaseAlt), Fluent elevation cards & 12px pill
    StealthMatte = 2,  // Matte diagonal carbon-graphite finish, machined steel bevel, recessed dark LCD
    PureOled = 3,      // Pitch #000000 OLED canvas & recessed black LCD, razor 1px hairline framing
    CinemaVelvet = 4,  // Deep theater darkroom with subtle overhead spotlight wash, borderless calm rail, satin pill
    HardwareRack = 5,  // Brushed/anodized faceplate sheen, 2-tone metallic bevel rim, recessed OLED/VFD LCD + LED strip
    EditorialPaper = 6,// Flat matte archival cotton/washi stock, fine 1px ink rules, serif headings, zero blur
    Atmospheric = 7,   // Environmental sky/water/patina gradient wash + themed rim (frost or rich satin pill)
    CyberHud = 8,      // Razor-sharp 2–6px HUD geometry, glowing 1.5px neon rim, recessed dark readout LCD
    EditorMatte = 9,   // Canonical opaque code-editor matte layering with crisp 1px theme hairline
};

// Rich presentation, grouping, material, and typography metadata paired 1:1 with flagship_theme_specs().
struct ThemeCatalogMeta {
    std::string id;
    std::string group;
    std::string description;
    std::string tag;
    ColorScheme default_scheme{ColorScheme::Dark};
    std::wstring title_font;
    std::wstring counter_font;
    double lcd_radius{8.0};
    double pane_border{1.0};
    bool recessed_lcd{false};
    ThemeMaterial material{ThemeMaterial::EditorMatte};
    double pill_radius{12.0};
    double card_radius{8.0};
    double pill_border{1.0};
    Rgba8 accent_secondary{0, 0, 0, 0}; // alpha > 0 activates dual-tone rims / atmospheric washes
    bool ambient_frost{false};          // For Atmospheric themes: true = tinted crystal frost pill, false = opaque satin
};

// Original 16 flagship & community-classic factories (preserved for backwards compatibility):
// 1. Cine (Reimagined cinema darkroom & warm spotlight — elevated clean-room edition)
[[nodiscard]] ThemeSpec make_cine_theme_spec();

// 2. Liquid Glass (Reimagined frosted glass player over deep readable slate)
[[nodiscard]] ThemeSpec make_liquid_glass_theme_spec();

// 3. Pure OLED (True #000000 OLED black with crisp Apple-style rose accent)
[[nodiscard]] ThemeSpec make_pure_oled_theme_spec();

// 4. Atelier (Editorial Print) — make_atelier_theme_spec() in tokens.hpp
// 5. Prism (Selective Optical Liquid — artwork-adaptive)
[[nodiscard]] ThemeSpec make_prism_theme_spec();

// 6. Rack 01 (Dieter Rams / Nagra Precision Hardware)
[[nodiscard]] ThemeSpec make_rack01_theme_spec();

// 7. Kino (Director's Screening Room — calibrated OLED black + warm tungsten)
[[nodiscard]] ThemeSpec make_kino_theme_spec();

// 8. Mica Native (Authentic Windows 11 Sun Valley craft)
[[nodiscard]] ThemeSpec make_mica_native_theme_spec();

// 9. Studio Deck (High-density crate-digger & DJ workstation)
[[nodiscard]] ThemeSpec make_studio_deck_theme_spec();

// 10. Catppuccin (Mocha dark / Latte light)
[[nodiscard]] ThemeSpec make_catppuccin_theme_spec();

// 11. Tokyo Night (Storm dark / Day light)
[[nodiscard]] ThemeSpec make_tokyo_night_theme_spec();

// 12. Nord (Polar Night dark / Snow Storm light)
[[nodiscard]] ThemeSpec make_nord_theme_spec();

// 13. Gruvbox (Warm retro analog dark / Soft cream light)
[[nodiscard]] ThemeSpec make_gruvbox_theme_spec();

// 14. Dracula (Obsidian violet dark / Alucard light)
[[nodiscard]] ThemeSpec make_dracula_theme_spec();

// 15. Rose Pine (Velvet slate & dusty rose dark / Dawn light)
[[nodiscard]] ThemeSpec make_rose_pine_theme_spec();

// 16. Solarized (Precision low-fatigue teal dark / Warm parchment light)
[[nodiscard]] ThemeSpec make_solarized_theme_spec();

// Returns all 56 curated flagship theme specifications (all WCAG AA/AAA verified in Dark + Light).
[[nodiscard]] std::vector<ThemeSpec> flagship_theme_specs();

// Returns 1:1 catalog metadata (groups, plain-English descriptions, typography & corner profiles)
// aligned with flagship_theme_specs().
[[nodiscard]] const std::vector<ThemeCatalogMeta>& flagship_theme_catalog_meta();

// Convenience lookup by theme id; returns nullptr if not found.
[[nodiscard]] const ThemeCatalogMeta* find_flagship_theme_meta(std::string_view id) noexcept;

} // namespace betteram::core
