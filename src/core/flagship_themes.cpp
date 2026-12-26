#include "betteram/core/flagship_themes.hpp"

namespace betteram::core {

namespace {

Oklch hex_oklch(const char* hex) noexcept {
    const auto parsed = parse_hex_rgba(hex);
    return rgba8_to_oklch(parsed.value_or(Rgba8{0, 0, 0, 255}));
}

ThemeSpec make_palette_theme(
    std::string id,
    std::string name,
    std::string version,
    LivelinessDials dials,
    std::uint8_t glass_surfaces,
    std::uint8_t glow_accents,
    const char* d_canvas,
    const char* d_surface,
    const char* d_elevated,
    const char* d_hairline,
    const char* d_ink,
    const char* d_sub,
    const char* d_accent,
    const char* l_canvas,
    const char* l_surface,
    const char* l_elevated,
    const char* l_hairline,
    const char* l_ink,
    const char* l_sub,
    const char* l_accent,
    const char* d_oled = nullptr,
    const char* l_oled = nullptr) {
    ThemeSpec spec{};
    spec.id = std::move(id);
    spec.name = std::move(name);
    spec.version = std::move(version);
    spec.dials = dials;
    spec.glass_surfaces = glass_surfaces;
    spec.glow_accents = glow_accents;

    spec.dark_tokens = {
        {"canvas", TokenLiteral{hex_oklch(d_canvas)}},
        {"surface", TokenLiteral{hex_oklch(d_surface)}},
        {"elevated", TokenLiteral{hex_oklch(d_elevated)}},
        {"hairline", TokenLiteral{hex_oklch(d_hairline)}},
        {"ink.primary.raw", TokenLiteral{hex_oklch(d_ink)}},
        {"ink.secondary.raw", TokenLiteral{hex_oklch(d_sub)}},
        {"accent.raw", TokenLiteral{hex_oklch(d_accent)}},
        {"ink.primary", TokenContrastGuard{"ink.primary.raw", "canvas", 7.0}},
        {"ink.secondary", TokenContrastGuard{"ink.secondary.raw", "canvas", 4.5}},
        {"ink.on_surface", TokenContrastGuard{"ink.primary.raw", "surface", 7.0}},
        {"ink.subtitle_on_surface", TokenContrastGuard{"ink.secondary.raw", "surface", 4.5}},
        {"accent.ink", TokenContrastGuard{"accent.raw", "surface", 4.5}},
    };
    if (d_oled != nullptr) {
        spec.dark_tokens.emplace("oled.screen", TokenLiteral{hex_oklch(d_oled)});
    }

    spec.light_tokens = {
        {"canvas", TokenLiteral{hex_oklch(l_canvas)}},
        {"surface", TokenLiteral{hex_oklch(l_surface)}},
        {"elevated", TokenLiteral{hex_oklch(l_elevated)}},
        {"hairline", TokenLiteral{hex_oklch(l_hairline)}},
        {"ink.primary.raw", TokenLiteral{hex_oklch(l_ink)}},
        {"ink.secondary.raw", TokenLiteral{hex_oklch(l_sub)}},
        {"accent.raw", TokenLiteral{hex_oklch(l_accent)}},
        {"ink.primary", TokenContrastGuard{"ink.primary.raw", "canvas", 7.0}},
        {"ink.secondary", TokenContrastGuard{"ink.secondary.raw", "canvas", 4.5}},
        {"ink.on_surface", TokenContrastGuard{"ink.primary.raw", "surface", 7.0}},
        {"ink.subtitle_on_surface", TokenContrastGuard{"ink.secondary.raw", "surface", 4.5}},
        {"accent.ink", TokenContrastGuard{"accent.raw", "surface", 4.5}},
    };
    if (l_oled != nullptr) {
        spec.light_tokens.emplace("oled.screen", TokenLiteral{hex_oklch(l_oled)});
    }

    spec.contrast_checks = {
        {"ink.primary", "canvas", 7.0},
        {"ink.secondary", "canvas", 4.5},
        {"ink.on_surface", "surface", 7.0},
        {"ink.subtitle_on_surface", "surface", 4.5},
        {"accent.ink", "surface", 4.5},
    };
    return spec;
}

} // namespace

// ============================================================================
// Audited & Revised Original 16 Flagship Factories
// ============================================================================

ThemeSpec make_prism_theme_spec() {
    ThemeSpec spec{};
    spec.id = "prism";
    spec.name = "Prism";
    spec.version = "2.0.0";
    spec.dials = LivelinessDials{.energy = 3, .rhythm = 2, .motion = 2};
    spec.glass_surfaces = 2;
    spec.glow_accents = 1;

    spec.dark_tokens = {
        {"canvas", TokenArtworkRef{ArtworkRole::Canvas}},
        {"surface", TokenArtworkRef{ArtworkRole::Surface}},
        {"elevated", TokenArtworkRef{ArtworkRole::Elevated}},
        {"accent.raw", TokenArtworkRef{ArtworkRole::Accent}},
        {"glow.tint", TokenArtworkRef{ArtworkRole::GlowTint}},
        {"hairline", TokenMix{"elevated", "ink.primary.raw", 0.18}},
        {"ink.primary.raw", TokenLiteral{hex_oklch("#F5F7FB")}},
        {"ink.secondary.raw", TokenLiteral{hex_oklch("#B8C3D4")}},
        {"ink.primary", TokenContrastGuard{"ink.primary.raw", "canvas", 7.0}},
        {"ink.secondary", TokenContrastGuard{"ink.secondary.raw", "canvas", 4.5}},
        {"ink.on_surface", TokenContrastGuard{"ink.primary.raw", "surface", 7.0}},
        {"ink.subtitle_on_surface", TokenContrastGuard{"ink.secondary.raw", "surface", 4.5}},
        {"accent.ink", TokenContrastGuard{"accent.raw", "surface", 4.5}},
    };

    spec.light_tokens = {
        {"canvas", TokenArtworkRef{ArtworkRole::Canvas}},
        {"surface", TokenArtworkRef{ArtworkRole::Surface}},
        {"elevated", TokenArtworkRef{ArtworkRole::Elevated}},
        {"accent.raw", TokenArtworkRef{ArtworkRole::Accent}},
        {"glow.tint", TokenArtworkRef{ArtworkRole::GlowTint}},
        {"hairline", TokenMix{"surface", "ink.primary.raw", 0.18}},
        {"ink.primary.raw", TokenLiteral{hex_oklch("#111620")}},
        {"ink.secondary.raw", TokenLiteral{hex_oklch("#444F60")}},
        {"ink.primary", TokenContrastGuard{"ink.primary.raw", "canvas", 7.0}},
        {"ink.secondary", TokenContrastGuard{"ink.secondary.raw", "canvas", 4.5}},
        {"ink.on_surface", TokenContrastGuard{"ink.primary.raw", "surface", 7.0}},
        {"ink.subtitle_on_surface", TokenContrastGuard{"ink.secondary.raw", "surface", 4.5}},
        {"accent.ink", TokenContrastGuard{"accent.raw", "surface", 4.5}},
    };

    spec.contrast_checks = {
        {"ink.primary", "canvas", 7.0},
        {"ink.secondary", "canvas", 4.5},
        {"ink.on_surface", "surface", 7.0},
        {"ink.subtitle_on_surface", "surface", 4.5},
        {"accent.ink", "surface", 4.5},
    };
    return spec;
}

ThemeSpec make_cine_theme_spec() {
    // Revised: deeper cinema darkroom separation, richer crimson spotlight, crisp gallery-mat light mode.
    return make_palette_theme(
        "cine", "Cine", "2.1.0", LivelinessDials{2, 3, 2}, 1, 1,
        "#09090D", "#12131B", "#1C1E2A", "#2C3042", "#F5F6FA", "#A4ABBE", "#FA445B",
        "#F3EFEA", "#FCFBF8", "#FFFFFF", "#DBD4C9", "#15141A", "#52505D", "#B41835");
}

ThemeSpec make_liquid_glass_theme_spec() {
    // Authentic Apple Liquid Glass (iOS 26 / macOS Tahoe): neutral smoked crystal in Dark mode and
    // frosted ice-quartz in Light mode — zero muddy blue paint so live DesktopAcrylicBackdrop and
    // refracted album artwork supply organic color through the glass.
    return make_palette_theme(
        "liquid-glass", "Liquid Glass", "2.1.0", LivelinessDials{3, 2, 2}, 2, 1,
        "#0E1014", "#181B22", "#262A34", "#4C5262", "#FAFAFC", "#B4BAC8", "#64D2FF",
        "#F0F2F7", "#F7F9FC", "#FFFFFF", "#D2D8E4", "#111318", "#4A5160", "#0062CC");
}

ThemeSpec make_pure_oled_theme_spec() {
    // Revised: true #000000 OLED canvas & screen; light mode fixed from flat white-on-white to crisp porcelain steps.
    return make_palette_theme(
        "pure-oled", "Pure OLED", "2.0.0", LivelinessDials{1, 2, 1}, 0, 0,
        "#000000", "#0B0B0F", "#15151C", "#272732", "#F8F8FB", "#A3A3B0", "#FF4A6B",
        "#F2F2F6", "#FAFAFD", "#FFFFFF", "#D8D8E2", "#0D0D12", "#4E4E5A", "#BA143B",
        "#000000", "#E8E8EE");
}

ThemeSpec make_rack01_theme_spec() {
    // Revised: fixed unreadable dark-on-dark oled.screen in light mode + sharper Dieter Rams brushed aluminum steps.
    return make_palette_theme(
        "rack-01", "Rack 01", "2.0.0", LivelinessDials{2, 2, 2}, 0, 1,
        "#111315", "#1A1D21", "#25292F", "#373C45", "#EDF0F4", "#A4ACB7", "#F0932B",
        "#E3E6EB", "#F2F4F7", "#FFFFFF", "#C4CBD4", "#15181C", "#4B525C", "#AD4C05",
        "#080A0C", "#DCE0E6");
}

ThemeSpec make_kino_theme_spec() {
    // Revised: richer velvet screening-room lift with warm 3200K tungsten gold and archival cream light mode.
    return make_palette_theme(
        "kino", "Kino", "2.0.0", LivelinessDials{2, 3, 3}, 1, 1,
        "#060608", "#111217", "#1B1D25", "#2D303C", "#F5F2EC", "#A7A3AD", "#E8AB5E",
        "#EDE9E0", "#F9F7F2", "#FFFFFF", "#D5CEC1", "#151417", "#524E57", "#8B510E");
}

ThemeSpec make_mica_native_theme_spec() {
    // Revised: balanced Windows 11 Sun Valley neutral layers with slightly softer high-contrast dark ink.
    return make_palette_theme(
        "mica-native", "Mica Native", "2.0.0", LivelinessDials{1, 1, 1}, 0, 0,
        "#1E1E1E", "#292929", "#343434", "#444444", "#F7F7F7", "#BEBEBE", "#60CDFF",
        "#EFF1F4", "#FAFAFC", "#FFFFFF", "#DADDE3", "#1A1A1A", "#575B62", "#005FB8");
}

ThemeSpec make_studio_deck_theme_spec() {
    // Revised: crisper graphite DJ console layers with vibrant mint cue indicator and recessed cue display.
    return make_palette_theme(
        "studio-deck", "Studio Deck", "2.1.0", LivelinessDials{2, 3, 1}, 0, 1,
        "#0C0F14", "#151B22", "#202833", "#344052", "#EEF3F8", "#9CA9BA", "#3ED9A6",
        "#E6ECF2", "#F5F8FC", "#FFFFFF", "#C6D0DD", "#111720", "#465466", "#0A6A4D",
        "#06080B", "#DAE2EC");
}

ThemeSpec make_catppuccin_theme_spec() {
    // Revised: Mocha with proper surface elevation (Crust/Mantle -> Base -> Surface0) & non-muddy Latte light mode.
    return make_palette_theme(
        "catppuccin", "Catppuccin", "2.0.0", LivelinessDials{2, 2, 1}, 0, 1,
        "#161622", "#1E1E2E", "#2B2C40", "#42445E", "#D6DEF8", "#A6ADC8", "#CBA6F7",
        "#ECEFF7", "#F7F8FC", "#FFFFFF", "#CCD1E0", "#2C2E42", "#545773", "#7B2CE0");
}

ThemeSpec make_tokyo_night_theme_spec() {
    // Revised: authentic Storm night depth + replaced muddy grey Day light mode with crisp indigo-mist daylight.
    return make_palette_theme(
        "tokyo-night", "Tokyo Night", "2.0.0", LivelinessDials{2, 3, 2}, 1, 1,
        "#151621", "#1D2030", "#282C42", "#3C4363", "#C8D3F5", "#96A2C9", "#7AA2F7",
        "#E9ECF5", "#F6F7FC", "#FFFFFF", "#CBD2E4", "#1C2745", "#48567A", "#1E5DD0");
}

ThemeSpec make_nord_theme_spec() {
    // Revised: clearer Polar Night layering & secondary ink hierarchy + crisp high-contrast Snow Storm blue accent.
    return make_palette_theme(
        "nord", "Nord", "2.0.0", LivelinessDials{1, 2, 1}, 0, 0,
        "#232832", "#2E3440", "#3B4252", "#4E586E", "#ECEFF4", "#B6C2D4", "#88C0D0",
        "#E7EDF5", "#F5F8FC", "#FFFFFF", "#C9D3E2", "#222731", "#475367", "#2F5B8A");
}

ThemeSpec make_gruvbox_theme_spec() {
    // Revised: warm analog charcoal dark + non-muddy sunlit cream light mode with natural AA golden-ochre accent.
    return make_palette_theme(
        "gruvbox", "Gruvbox", "2.0.0", LivelinessDials{2, 2, 1}, 0, 0,
        "#1B1D1E", "#262524", "#363330", "#4F4843", "#EFE0B9", "#C0B196", "#FABD2F",
        "#F2E6C2", "#FBF5DF", "#FFFDF6", "#D6C59C", "#262320", "#5B5148", "#945506");
}

ThemeSpec make_dracula_theme_spec() {
    // Revised: crisp obsidian-violet layering + unified cool-ivory Alucard light mode (fixed warm/cool surface clash).
    return make_palette_theme(
        "dracula", "Dracula", "2.0.0", LivelinessDials{3, 2, 2}, 0, 1,
        "#1A1B25", "#242633", "#313446", "#474B63", "#F8F8F2", "#BFC4E2", "#BD93F9",
        "#EFEDF8", "#FAF9FE", "#FFFFFF", "#D4CFE8", "#212230", "#52546F", "#6B27D6");
}

ThemeSpec make_rose_pine_theme_spec() {
    // Revised: crisper Moon/Velvet secondary legibility + refined Dawn light mode that passes AA/AAA natively.
    return make_palette_theme(
        "rose-pine", "Rose Pine", "2.0.0", LivelinessDials{2, 2, 1}, 0, 1,
        "#181623", "#211F31", "#2C2941", "#44405C", "#E4E2F6", "#A6A1C2", "#EBBCBA",
        "#F5EEE6", "#FDF9F4", "#FFFFFF", "#DDD2C9", "#383352", "#615C7A", "#9E3E5D");
}

ThemeSpec make_solarized_theme_spec() {
    // Revised: lifted dark cyan accent to clear AA naturally + crisp sunlit Solarized parchment light mode.
    return make_palette_theme(
        "solarized", "Solarized", "2.0.0", LivelinessDials{1, 2, 1}, 0, 0,
        "#002630", "#073542", "#0F4554", "#245B6B", "#F0EAD8", "#9EB0B0", "#35B8AE",
        "#F3ECD8", "#FDF8EB", "#FFFDF7", "#D6CCB5", "#073440", "#485E65", "#1468A3");
}

// ============================================================================
// Complete 56-Theme Curated Flagship Catalog
// ============================================================================

std::vector<ThemeSpec> flagship_theme_specs() {
    return {
        // --------------------------------------------------------------------
        // Group 1: Cinema & OLED (9 themes)
        // --------------------------------------------------------------------
        make_cine_theme_spec(),
        make_pure_oled_theme_spec(),
        make_kino_theme_spec(),
        make_liquid_glass_theme_spec(),
        make_palette_theme(
            "obsidian-crimson", "Obsidian Crimson", "2.0.0", LivelinessDials{2, 3, 2}, 0, 1,
            "#070406", "#14090E", "#231019", "#4D1D2D", "#FCF2F5", "#C4A3AE", "#FF3D5E",
            "#F7ECEF", "#FEF8F9", "#FFFFFF", "#E3C9D0", "#210E14", "#664650", "#AE1134"),
        make_palette_theme(
            "midnight-sapphire", "Midnight Sapphire", "2.0.0", LivelinessDials{2, 2, 2}, 0, 1,
            "#04091A", "#0A1634", "#132654", "#284885", "#EFF5FF", "#9BB4DA", "#57ABFF",
            "#E9F0FB", "#F6F9FF", "#FFFFFF", "#C1D3EE", "#0D1A36", "#44587D", "#1252B8"),
        make_palette_theme(
            "velvet-noir", "Velvet Noir", "2.0.0", LivelinessDials{2, 2, 2}, 0, 1,
            "#0E0714", "#1C0E26", "#2C173B", "#4B2B61", "#F8F1FC", "#B8A4CA", "#EEA9DE",
            "#F5EEF9", "#FCF9FE", "#FFFFFF", "#DACCE6", "#1F1229", "#5E4B6E", "#8E267A"),
        make_palette_theme(
            "carbon-stealth", "Carbon Stealth", "2.0.0", LivelinessDials{1, 2, 1}, 0, 0,
            "#090A0C", "#121418", "#1B1F25", "#333C47", "#F2F5F8", "#9CA7B4", "#4CC9F0",
            "#EAECEF", "#F5F7F9", "#FFFFFF", "#C6CED7", "#11151B", "#4A5461", "#0D6A8A",
            "#040507", "#DCE2E8"),
        make_palette_theme(
            "eclipse-gold", "Eclipse Gold", "2.0.0", LivelinessDials{2, 3, 2}, 0, 1,
            "#000000", "#0C0B08", "#18150F", "#4A3A18", "#FAF5EA", "#B8AE9A", "#F5C242",
            "#F3EFE4", "#FCF9F0", "#FFFFFF", "#D8CEB6", "#18140C", "#595140", "#915B00",
            "#000000", "#E7E0CE"),

        // --------------------------------------------------------------------
        // Group 2: Editor Classics (18 themes)
        // --------------------------------------------------------------------
        make_catppuccin_theme_spec(),
        make_tokyo_night_theme_spec(),
        make_nord_theme_spec(),
        make_gruvbox_theme_spec(),
        make_dracula_theme_spec(),
        make_rose_pine_theme_spec(),
        make_solarized_theme_spec(),
        make_palette_theme(
            "one-dark-pro", "One Dark Pro", "1.0.0", LivelinessDials{2, 2, 1}, 0, 1,
            "#1E222A", "#262B35", "#313744", "#454D5E", "#E6ECF5", "#A2ACC0", "#61AFEF",
            "#EFEFF2", "#FAFAFC", "#FFFFFF", "#D1D5DF", "#1F232B", "#525866", "#1C62B9"),
        make_palette_theme(
            "monokai-pro", "Monokai Pro", "1.0.0", LivelinessDials{2, 3, 2}, 0, 1,
            "#1E1C1E", "#29262A", "#373338", "#4D484F", "#FCFCFA", "#B8B2BA", "#FF668C",
            "#F5F1EE", "#FCF9F7", "#FFFFFF", "#DCD3CC", "#241F24", "#5F555E", "#BD2150"),
        make_palette_theme(
            "kanagawa", "Kanagawa", "1.0.0", LivelinessDials{2, 2, 1}, 0, 1,
            "#15151C", "#1F1F29", "#2A2A37", "#414154", "#ECE7D5", "#AEA99C", "#7FB4CA",
            "#F2ECDC", "#FAF6EB", "#FFFDF8", "#D6CCB6", "#23212E", "#5A5562", "#266380"),
        make_palette_theme(
            "ayu-mirage", "Ayu Mirage", "1.0.0", LivelinessDials{2, 2, 1}, 0, 1,
            "#171C26", "#202734", "#2B3445", "#3F4C63", "#ECEBE6", "#A4B0C2", "#FFCC66",
            "#F2F4F7", "#FAFAFC", "#FFFFFF", "#D1D8E2", "#1C2430", "#525D6E", "#A65300"),
        make_palette_theme(
            "everforest", "Everforest", "1.0.0", LivelinessDials{1, 2, 1}, 0, 0,
            "#1F262A", "#293237", "#343F45", "#49575E", "#E9E2CE", "#A7B3A8", "#A7C080",
            "#F1ECDC", "#FAF7EC", "#FFFDF7", "#D5CEB8", "#27312B", "#556158", "#3B6E36"),
        make_palette_theme(
            "palenight", "Palenight", "1.0.0", LivelinessDials{2, 2, 2}, 1, 1,
            "#1E2130", "#272B3E", "#333850", "#495070", "#EBEEFC", "#A6AECB", "#C792EA",
            "#EFEFF8", "#F9F9FE", "#FFFFFF", "#D2D3E8", "#22253A", "#545875", "#7B34B8"),
        make_palette_theme(
            "synthwave-84", "Synthwave 84", "2.0.0", LivelinessDials{3, 3, 2}, 0, 2,
            "#150D2A", "#211542", "#311E5E", "#5A389E", "#FAF2FF", "#C2B2E6", "#FF54BE",
            "#F4EEFA", "#FCF9FF", "#FFFFFF", "#D6C6EB", "#22153B", "#5A477A", "#B61874",
            "#0B0617", "#E6DDF5"),
        make_palette_theme(
            "horizon", "Horizon", "1.0.0", LivelinessDials{2, 2, 2}, 0, 1,
            "#171922", "#222430", "#2E3140", "#45495E", "#F5EDE8", "#B3A8AC", "#F4707E",
            "#F8F0EC", "#FDF9F7", "#FFFFFF", "#E0CFC9", "#241D24", "#5F525A", "#B82942"),
        make_palette_theme(
            "night-owl", "Night Owl", "1.0.0", LivelinessDials{2, 2, 1}, 0, 1,
            "#01111F", "#071D30", "#102B44", "#224466", "#E8F1FA", "#95B0CC", "#7FDBCA",
            "#ECF3F8", "#F7FBFD", "#FFFFFF", "#C6D9E6", "#0D2438", "#425E75", "#0B6E63"),
        make_palette_theme(
            "dracula-soft", "Dracula Soft", "1.0.0", LivelinessDials{2, 2, 1}, 0, 1,
            "#21222C", "#2A2C39", "#363848", "#4C4F64", "#F2F2EC", "#B4B7CE", "#E698C8",
            "#F3F1F8", "#FBF9FE", "#FFFFFF", "#D8D3E6", "#272836", "#585A72", "#9A3077"),
        make_palette_theme(
            "github-dimmed", "GitHub Dimmed", "1.0.0", LivelinessDials{1, 2, 1}, 0, 0,
            "#191E24", "#22272E", "#2D333B", "#444C56", "#E6EDF3", "#9BA6B2", "#58A6FF",
            "#F0F3F6", "#F8FAFC", "#FFFFFF", "#D0D7DE", "#1F2328", "#57606A", "#0969DA"),

        // --------------------------------------------------------------------
        // Group 3: Editorial & Paper (7 themes)
        // --------------------------------------------------------------------
        make_atelier_theme_spec(),
        make_palette_theme(
            "warm-linen", "Warm Linen", "2.0.0", LivelinessDials{1, 2, 1}, 0, 0,
            "#1B1814", "#26221C", "#332D25", "#4D4438", "#F7F2EA", "#BEB5A6", "#E89A60",
            "#F4EDE0", "#FBF7EE", "#FFFFFF", "#DCD0BC", "#221C15", "#5D5244", "#9E4512"),
        make_palette_theme(
            "kyoto-matcha", "Kyoto Matcha", "2.0.0", LivelinessDials{1, 2, 1}, 0, 0,
            "#101711", "#19241A", "#243425", "#3B523C", "#F0F5EC", "#A7B8A2", "#95CF78",
            "#EEF3E6", "#F8FAF2", "#FFFFFF", "#CBD5BC", "#182418", "#4B5C47", "#356B22"),
        make_palette_theme(
            "sand-dune", "Sand Dune", "2.0.0", LivelinessDials{1, 2, 1}, 0, 0,
            "#1D1710", "#2A2116", "#382C1E", "#57452F", "#F8F1E4", "#C2B39B", "#F0B64D",
            "#F3E8D4", "#FBF4E7", "#FFFDF8", "#D9C7A8", "#241B10", "#61523E", "#945705"),
        make_palette_theme(
            "espresso-roast", "Espresso Roast", "2.0.0", LivelinessDials{2, 2, 1}, 0, 0,
            "#110A07", "#1C110C", "#2A1B13", "#4A3124", "#F7EEE7", "#BFA898", "#EC9F59",
            "#F2E8DF", "#FBF5F0", "#FFFFFF", "#DAC7B8", "#21140E", "#614C40", "#9B480E"),
        make_palette_theme(
            "cream-parchment", "Cream Parchment", "2.0.0", LivelinessDials{1, 2, 1}, 0, 0,
            "#171413", "#231E1C", "#302A27", "#4A413D", "#F7F1E9", "#BCB1A6", "#E88292",
            "#F5EFE0", "#FCF8EC", "#FFFDF6", "#DBD0B8", "#201916", "#5D524A", "#8F1E3A"),
        make_palette_theme(
            "terracotta-clay", "Terracotta Clay", "2.0.0", LivelinessDials{2, 2, 1}, 0, 0,
            "#1D110E", "#2C1914", "#3B231C", "#5E392E", "#FAF0EB", "#C6AAA0", "#F78762",
            "#F6E7DE", "#FCF4EE", "#FFFFFF", "#DFC3B4", "#281611", "#664C42", "#A83814"),

        // --------------------------------------------------------------------
        // Group 4: Hardware & Studio (11 themes)
        // --------------------------------------------------------------------
        make_rack01_theme_spec(),
        make_studio_deck_theme_spec(),
        make_mica_native_theme_spec(),
        make_prism_theme_spec(),
        make_palette_theme(
            "teenage-field", "Teenage Field", "2.0.0", LivelinessDials{2, 3, 2}, 0, 1,
            "#111214", "#1B1D20", "#272A2E", "#3E434A", "#F5F6F7", "#A4ABB3", "#FF7230",
            "#E2E5E8", "#EFF1F4", "#FFFFFF", "#BAC1C9", "#121417", "#4B525A", "#BA3C00",
            "#08090B", "#D8DDE3"),
        make_palette_theme(
            "braun-66", "Braun 66", "2.0.0", LivelinessDials{1, 2, 1}, 0, 0,
            "#151614", "#20221F", "#2D302B", "#464B44", "#F2F3EE", "#A9AEA4", "#4AE084",
            "#DFDDD4", "#ECEBE2", "#F7F6F0", "#C1BFB4", "#171916", "#4D524B", "#14753A",
            "#0A0B09", "#D4D2C7"),
        make_palette_theme(
            "marantz-champagne", "Marantz Champagne", "2.0.0", LivelinessDials{2, 2, 1}, 0, 1,
            "#191610", "#262117", "#352E20", "#544933", "#F8F2E4", "#BEB49E", "#3CD4FF",
            "#E9E0C9", "#F3ECDA", "#FCF8EE", "#C9BEA0", "#1C1810", "#574E3D", "#086CA6",
            "#070B10", "#DDD3B8"),
        make_palette_theme(
            "ssl-console", "SSL Console", "2.0.0", LivelinessDials{2, 3, 1}, 0, 1,
            "#101419", "#192028", "#242D38", "#3B485A", "#EEF3F8", "#9FACC0", "#5AB2FF",
            "#E2E8EE", "#F2F5F9", "#FFFFFF", "#BFC9D6", "#131922", "#485566", "#115BA8",
            "#06090D", "#D7DFE8"),
        make_palette_theme(
            "neve-cobalt", "Neve Cobalt", "2.0.0", LivelinessDials{2, 2, 1}, 0, 1,
            "#0E1B2B", "#162A42", "#203B5C", "#365B87", "#EFF5FC", "#9FB6D4", "#FF7264",
            "#E3EBF5", "#F3F7FC", "#FFFFFF", "#BCCBE0", "#101E30", "#455973", "#B5251E",
            "#060E18", "#D4DFEE"),
        make_palette_theme(
            "moog-walnut", "Moog Walnut", "2.0.0", LivelinessDials{2, 2, 1}, 0, 1,
            "#1A110B", "#291B11", "#3B2719", "#61432C", "#F9F1E6", "#C2B09B", "#FFA433",
            "#EFE4D4", "#FAF3E8", "#FFFDF8", "#D2C0A6", "#22170E", "#5E4D3C", "#9A4F02",
            "#0A0604", "#E2D4C0"),
        make_palette_theme(
            "tape-machine-78", "Tape Machine 78", "2.0.0", LivelinessDials{2, 2, 2}, 0, 1,
            "#131518", "#1E2226", "#2A2F36", "#444B56", "#F4F2EC", "#AAAFB6", "#F5C44C",
            "#E7E9EC", "#F5F6F7", "#FFFFFF", "#C4CAD1", "#171A1E", "#4E555E", "#8F5C02",
            "#080A0D", "#DCDFE3"),

        // --------------------------------------------------------------------
        // Group 5: Nature & Atmosphere (11 themes)
        // --------------------------------------------------------------------
        make_palette_theme(
            "aurora-borealis", "Aurora Borealis", "2.0.0", LivelinessDials{3, 2, 2}, 1, 1,
            "#06131D", "#0D2233", "#16354D", "#285878", "#ECFAF7", "#95C0C4", "#3BF0B8",
            "#E6F5F3", "#F4FCFA", "#FFFFFF", "#BBDCD7", "#0C2428", "#3D5F64", "#086E56"),
        make_palette_theme(
            "sakura-mist", "Sakura Mist", "2.0.0", LivelinessDials{2, 2, 2}, 1, 1,
            "#1C1119", "#2A1A26", "#3A2435", "#5B3B54", "#FDF0F7", "#C4A6BC", "#FF99C8",
            "#FBEBF1", "#FFF6FA", "#FFFFFF", "#E4C5D3", "#2C1623", "#694A5C", "#B0205E"),
        make_palette_theme(
            "deep-ocean", "Deep Ocean", "2.0.0", LivelinessDials{2, 2, 2}, 1, 1,
            "#03101F", "#081E38", "#0F3057", "#214E82", "#ECF6FF", "#94B7D6", "#3CCBFF",
            "#E6F2FA", "#F4FAFE", "#FFFFFF", "#BAD4E8", "#0A2036", "#3B5B75", "#05619E"),
        make_palette_theme(
            "emerald-forest", "Emerald Forest", "2.0.0", LivelinessDials{2, 2, 1}, 0, 1,
            "#061810", "#0D291C", "#163D2A", "#296045", "#EDF8F2", "#97BFAA", "#3CE696",
            "#E7F3EB", "#F5FBF7", "#FFFFFF", "#BDD8C7", "#0E261A", "#406150", "#0C6E42"),
        make_palette_theme(
            "sunset-boulevard", "Sunset Boulevard", "2.0.0", LivelinessDials{3, 2, 2}, 0, 1,
            "#1B0F22", "#2B1835", "#3E224C", "#613873", "#FCF0EB", "#C4A8BE", "#FF805E",
            "#FAEEE7", "#FEF7F3", "#FFFFFF", "#E4C9BC", "#2B1726", "#664C5E", "#B53414"),
        make_palette_theme(
            "cyberpunk-2077", "Cyberpunk 2077", "2.0.0", LivelinessDials{3, 3, 2}, 0, 2,
            "#070914", "#10152B", "#1B2347", "#384682", "#F5F7FF", "#A2AEE0", "#F8E71C",
            "#EAEEF6", "#F6F8FC", "#FFFFFF", "#C2CCE0", "#0F152B", "#455078", "#7A5D00",
            "#04050B", "#DCE2EE"),
        make_palette_theme(
            "vaporwave-miami", "Vaporwave Miami", "2.0.0", LivelinessDials{3, 3, 2}, 1, 2,
            "#180D2B", "#261642", "#37205E", "#593794", "#F9F2FF", "#BCA9E2", "#3FF0EB",
            "#F1EBFA", "#FAF7FF", "#FFFFFF", "#D3C2EB", "#22143B", "#58467A", "#006B7A"),
        make_palette_theme(
            "lavender-dusk", "Lavender Dusk", "2.0.0", LivelinessDials{2, 2, 1}, 0, 1,
            "#151226", "#211D3B", "#2F2A54", "#4C4482", "#F4F2FD", "#B0A9D4", "#BEA6FF",
            "#F0EEFA", "#FAF9FE", "#FFFFFF", "#D2CAE8", "#1F1A3B", "#544D75", "#5C38C4"),
        make_palette_theme(
            "arctic-frost", "Arctic Frost", "2.0.0", LivelinessDials{1, 2, 1}, 1, 0,
            "#091522", "#102438", "#1A3652", "#31587D", "#F0F8FF", "#9EBAD4", "#70D6FF",
            "#E6F2FA", "#F4FAFE", "#FFFFFF", "#B9D3E8", "#0E2033", "#435B73", "#086296"),
        make_palette_theme(
            "amber-desert", "Amber Desert", "2.0.0", LivelinessDials{2, 2, 1}, 0, 1,
            "#1C120B", "#2B1C11", "#3D2818", "#61422A", "#FAF1E6", "#C4AC94", "#FAA938",
            "#F7ECDF", "#FDF7EF", "#FFFDF8", "#DFC8AE", "#261A0E", "#64503B", "#9A4E04"),
        make_palette_theme(
            "copper-oxide", "Copper Oxide", "2.0.0", LivelinessDials{2, 2, 1}, 0, 1,
            "#191411", "#261E19", "#362A22", "#564134", "#F4F2EE", "#B5ACA2", "#42DEC8",
            "#F2EDE7", "#FAF7F3", "#FFFFFF", "#D6C9BC", "#211B16", "#5C5147", "#096D63"),
    };
}

const std::vector<ThemeCatalogMeta>& flagship_theme_catalog_meta() {
    static const std::vector<ThemeCatalogMeta> kMeta = [] {
        std::vector<ThemeCatalogMeta> list = {
        // --------------------------------------------------------------------
        // Group 1: Cinema & OLED (9 themes)
        // --------------------------------------------------------------------
        ThemeCatalogMeta{
            .id = "cine",
            .group = "Cinema & OLED",
            .description = "Reimagined theater dark mode with a warm crimson spotlight, satin-matte player bar, and a calm, borderless sidebar.",
            .tag = "Popular",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"",
            .lcd_radius = 12.0,
            .pane_border = 0.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::CinemaVelvet,
            .pill_radius = 16.0,
            .card_radius = 10.0,
            .pill_border = 1.0,
            .accent_secondary = Rgba8{250, 68, 91, 255},
        },
        ThemeCatalogMeta{
            .id = "pure-oled",
            .group = "Cinema & OLED",
            .description = "True pitch-black #000000 background built for OLED screens, paired with crisp hairline framing and a recessed black player.",
            .tag = "OLED",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"",
            .lcd_radius = 8.0,
            .pane_border = 1.0,
            .recessed_lcd = true,
            .material = ThemeMaterial::PureOled,
            .pill_radius = 10.0,
            .card_radius = 8.0,
            .pill_border = 1.0,
        },
        ThemeCatalogMeta{
            .id = "kino",
            .group = "Cinema & OLED",
            .description = "Private screening-room dark mode with soft 3200K tungsten gold overhead spotlight and zero visual clutter.",
            .tag = "Cinema",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"",
            .lcd_radius = 12.0,
            .pane_border = 0.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::CinemaVelvet,
            .pill_radius = 16.0,
            .card_radius = 10.0,
            .pill_border = 1.0,
            .accent_secondary = Rgba8{232, 171, 94, 255},
        },
        ThemeCatalogMeta{
            .id = "liquid-glass",
            .group = "Cinema & OLED",
            .description = "Translucent frosted crystal glass with live desktop Acrylic blur, diagonal specular lens rims, and floating pill depth.",
            .tag = "Glass",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"",
            .lcd_radius = 16.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::LiquidGlass,
            .pill_radius = 26.0,
            .card_radius = 14.0,
            .pill_border = 1.25,
        },
        ThemeCatalogMeta{
            .id = "obsidian-crimson",
            .group = "Cinema & OLED",
            .description = "Volcanic obsidian black lit by a ruby-crimson spotlight wash and crisp ruby-edged satin panels.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"",
            .lcd_radius = 10.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::CinemaVelvet,
            .pill_radius = 14.0,
            .card_radius = 8.0,
            .pill_border = 1.0,
            .accent_secondary = Rgba8{214, 28, 62, 255},
        },
        ThemeCatalogMeta{
            .id = "midnight-sapphire",
            .group = "Cinema & OLED",
            .description = "Deep royal sapphire-navy panels with a luminous cobalt depth wash that keeps album artwork center stage.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"",
            .lcd_radius = 10.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::CinemaVelvet,
            .pill_radius = 14.0,
            .card_radius = 8.0,
            .pill_border = 1.0,
            .accent_secondary = Rgba8{46, 118, 232, 255},
        },
        ThemeCatalogMeta{
            .id = "velvet-noir",
            .group = "Cinema & OLED",
            .description = "Rich plum-burgundy jazz lounge atmosphere with silky champagne-orchid highlights and borderless panels.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"",
            .lcd_radius = 14.0,
            .pane_border = 0.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::CinemaVelvet,
            .pill_radius = 16.0,
            .card_radius = 10.0,
            .pill_border = 1.0,
            .accent_secondary = Rgba8{180, 96, 196, 255},
        },
        ThemeCatalogMeta{
            .id = "carbon-stealth",
            .group = "Cinema & OLED",
            .description = "Opaque matte carbon-graphite stealth finish with machined steel bevels, cold steel-cyan precision trim, and a recessed player display.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"Cascadia Mono, Consolas",
            .lcd_radius = 4.0,
            .pane_border = 1.0,
            .recessed_lcd = true,
            .material = ThemeMaterial::StealthMatte,
            .pill_radius = 6.0,
            .card_radius = 5.0,
            .pill_border = 1.5,
            .accent_secondary = Rgba8{148, 163, 184, 255},
        },
        ThemeCatalogMeta{
            .id = "eclipse-gold",
            .group = "Cinema & OLED",
            .description = "Total-eclipse pitch black lit by a warm solar-gold corona — razor crisp on OLED and high-contrast monitors.",
            .tag = "New",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"",
            .lcd_radius = 8.0,
            .pane_border = 1.0,
            .recessed_lcd = true,
            .material = ThemeMaterial::PureOled,
            .pill_radius = 10.0,
            .card_radius = 8.0,
            .pill_border = 1.25,
            .accent_secondary = Rgba8{245, 194, 66, 255},
        },

        // --------------------------------------------------------------------
        // Group 2: Editor Classics (18 themes)
        // --------------------------------------------------------------------
        ThemeCatalogMeta{
            .id = "catppuccin",
            .group = "Editor Classics",
            .description = "Cozy pastel lavender and soft dark plum surfaces (Mocha in Dark, Latte in Light) with crisp matte elevation.",
            .tag = "Popular",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"",
            .lcd_radius = 10.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::EditorMatte,
            .pill_radius = 12.0,
            .card_radius = 10.0,
            .pill_border = 1.0,
        },
        ThemeCatalogMeta{
            .id = "tokyo-night",
            .group = "Editor Classics",
            .description = "Crisp midnight indigo inspired by Tokyo neon skies, paired with electric sky-blue accents and a clean daylight mode.",
            .tag = "Popular",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"Cascadia Mono, Consolas",
            .lcd_radius = 8.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::EditorMatte,
            .pill_radius = 10.0,
            .card_radius = 8.0,
            .pill_border = 1.0,
            .accent_secondary = Rgba8{187, 154, 247, 255},
        },
        ThemeCatalogMeta{
            .id = "nord",
            .group = "Editor Classics",
            .description = "Calm Arctic blue-grey minimalism with soft icy frost highlights, built for clean, distraction-free listening.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"",
            .lcd_radius = 6.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::EditorMatte,
            .pill_radius = 8.0,
            .card_radius = 6.0,
            .pill_border = 1.0,
        },
        ThemeCatalogMeta{
            .id = "gruvbox",
            .group = "Editor Classics",
            .description = "Warm retro analog charcoal with golden-amber accents, crisp 4px corners, and classic serif titles.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Georgia",
            .counter_font = L"Cascadia Mono, Consolas",
            .lcd_radius = 4.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::EditorMatte,
            .pill_radius = 5.0,
            .card_radius = 4.0,
            .pill_border = 1.0,
        },
        ThemeCatalogMeta{
            .id = "dracula",
            .group = "Editor Classics",
            .description = "Bold obsidian-purple dark mode with vibrant violet highlights, crisp text, and a matching Alucard light theme.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"Cascadia Mono, Consolas",
            .lcd_radius = 8.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::EditorMatte,
            .pill_radius = 10.0,
            .card_radius = 8.0,
            .pill_border = 1.0,
            .accent_secondary = Rgba8{255, 121, 198, 255},
        },
        ThemeCatalogMeta{
            .id = "rose-pine",
            .group = "Editor Classics",
            .description = "Soft velvet slate with muted dusty-rose highlights — warm, calm, and low-glare for evening sessions.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"",
            .lcd_radius = 10.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::EditorMatte,
            .pill_radius = 12.0,
            .card_radius = 10.0,
            .pill_border = 1.0,
        },
        ThemeCatalogMeta{
            .id = "solarized",
            .group = "Editor Classics",
            .description = "Classic precision-balanced deep teal dark mode and warm parchment light mode engineered to reduce eye strain.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"",
            .lcd_radius = 6.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::EditorMatte,
            .pill_radius = 8.0,
            .card_radius = 6.0,
            .pill_border = 1.0,
        },
        ThemeCatalogMeta{
            .id = "one-dark-pro",
            .group = "Editor Classics",
            .description = "Iconic balanced slate-charcoal workspace with crisp azure-blue accents and an airy One Light daytime mode.",
            .tag = "Popular",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"Cascadia Mono, Consolas",
            .lcd_radius = 8.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::EditorMatte,
            .pill_radius = 10.0,
            .card_radius = 8.0,
            .pill_border = 1.0,
        },
        ThemeCatalogMeta{
            .id = "monokai-pro",
            .group = "Editor Classics",
            .description = "Warm espresso-graphite studio dark mode energized by signature Monokai coral-pink highlights and sharp corners.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"Cascadia Mono, Consolas",
            .lcd_radius = 4.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::EditorMatte,
            .pill_radius = 5.0,
            .card_radius = 4.0,
            .pill_border = 1.0,
        },
        ThemeCatalogMeta{
            .id = "kanagawa",
            .group = "Editor Classics",
            .description = "Inspired by Hokusai's Great Wave: deep sumi-ink indigo with wave-aqua highlights and warm Lotus paper light mode.",
            .tag = "New",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"",
            .lcd_radius = 6.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::EditorMatte,
            .pill_radius = 8.0,
            .card_radius = 6.0,
            .pill_border = 1.0,
        },
        ThemeCatalogMeta{
            .id = "ayu-mirage",
            .group = "Editor Classics",
            .description = "Silky deep maritime slate paired with warm glowing tangerine-gold accents for effortless late-night browsing.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"Cascadia Mono, Consolas",
            .lcd_radius = 6.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::EditorMatte,
            .pill_radius = 8.0,
            .card_radius = 6.0,
            .pill_border = 1.0,
        },
        ThemeCatalogMeta{
            .id = "everforest",
            .group = "Editor Classics",
            .description = "Restful mossy pine-charcoal and organic leaf-green accents designed for long, low-fatigue sessions.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"",
            .lcd_radius = 6.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::EditorMatte,
            .pill_radius = 8.0,
            .card_radius = 6.0,
            .pill_border = 1.0,
        },
        ThemeCatalogMeta{
            .id = "palenight",
            .group = "Editor Classics",
            .description = "Smooth twilight indigo-violet dark mode accented with luminous orchid purple and soft matte cards.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"",
            .lcd_radius = 10.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::EditorMatte,
            .pill_radius = 12.0,
            .card_radius = 10.0,
            .pill_border = 1.0,
        },
        ThemeCatalogMeta{
            .id = "synthwave-84",
            .group = "Editor Classics",
            .description = "Retro 1980s neon-indigo outrun HUD lit by dual electric hot-pink and laser-cyan rims.",
            .tag = "New",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"Cascadia Mono, Consolas",
            .lcd_radius = 4.0,
            .pane_border = 1.0,
            .recessed_lcd = true,
            .material = ThemeMaterial::CyberHud,
            .pill_radius = 6.0,
            .card_radius = 6.0,
            .pill_border = 1.5,
            .accent_secondary = Rgba8{54, 249, 246, 255},
        },
        ThemeCatalogMeta{
            .id = "horizon",
            .group = "Editor Classics",
            .description = "Warm dusk charcoal paired with glowing coral-sunset highlights and soft peach-tinted light panels.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"",
            .lcd_radius = 8.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::EditorMatte,
            .pill_radius = 10.0,
            .card_radius = 8.0,
            .pill_border = 1.0,
        },
        ThemeCatalogMeta{
            .id = "night-owl",
            .group = "Editor Classics",
            .description = "Deep ocean-navy night mode with crisp turquoise highlights crafted specifically for dim rooms.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"Cascadia Mono, Consolas",
            .lcd_radius = 8.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::EditorMatte,
            .pill_radius = 10.0,
            .card_radius = 8.0,
            .pill_border = 1.0,
        },
        ThemeCatalogMeta{
            .id = "dracula-soft",
            .group = "Editor Classics",
            .description = "Gentler, lower-glare amethyst slate with pastel orchid-pink highlights for relaxed all-day listening.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"",
            .lcd_radius = 10.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::EditorMatte,
            .pill_radius = 12.0,
            .card_radius = 10.0,
            .pill_border = 1.0,
        },
        ThemeCatalogMeta{
            .id = "github-dimmed",
            .group = "Editor Classics",
            .description = "Clean, familiar low-glare graphite-blue with crisp sky-blue accents and a bright GitHub-style light mode.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"Cascadia Mono, Consolas",
            .lcd_radius = 6.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::EditorMatte,
            .pill_radius = 8.0,
            .card_radius = 6.0,
            .pill_border = 1.0,
        },

        // --------------------------------------------------------------------
        // Group 3: Editorial & Paper (7 themes)
        // --------------------------------------------------------------------
        ThemeCatalogMeta{
            .id = "atelier",
            .group = "Editorial & Paper",
            .description = "Matte archival cotton paper with classic serif headings, fine 1px ink rules, and deep forest-green ink.",
            .tag = "",
            .default_scheme = ColorScheme::Light,
            .title_font = L"Georgia",
            .counter_font = L"",
            .lcd_radius = 4.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::EditorialPaper,
            .pill_radius = 6.0,
            .card_radius = 4.0,
            .pill_border = 1.0,
        },
        ThemeCatalogMeta{
            .id = "warm-linen",
            .group = "Editorial & Paper",
            .description = "Sunlit natural flax and ivory paper with burnished sienna ink — flat matte, bright, and glare-free.",
            .tag = "",
            .default_scheme = ColorScheme::Light,
            .title_font = L"Georgia",
            .counter_font = L"",
            .lcd_radius = 4.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::EditorialPaper,
            .pill_radius = 6.0,
            .card_radius = 4.0,
            .pill_border = 1.0,
        },
        ThemeCatalogMeta{
            .id = "kyoto-matcha",
            .group = "Editorial & Paper",
            .description = "Serene Japanese washi paper accented with stone-ground matcha green, plus a tranquil cypress dark mode.",
            .tag = "New",
            .default_scheme = ColorScheme::Light,
            .title_font = L"Georgia",
            .counter_font = L"",
            .lcd_radius = 4.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::EditorialPaper,
            .pill_radius = 6.0,
            .card_radius = 4.0,
            .pill_border = 1.0,
        },
        ThemeCatalogMeta{
            .id = "sand-dune",
            .group = "Editorial & Paper",
            .description = "Warm sunlit travertine and desert cream paper stock accented with rich golden bronze and editorial serif type.",
            .tag = "",
            .default_scheme = ColorScheme::Light,
            .title_font = L"Georgia",
            .counter_font = L"",
            .lcd_radius = 4.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::EditorialPaper,
            .pill_radius = 6.0,
            .card_radius = 4.0,
            .pill_border = 1.0,
        },
        ThemeCatalogMeta{
            .id = "espresso-roast",
            .group = "Editorial & Paper",
            .description = "Rich dark-roasted coffee matte card stock with warm caramel crema highlights and an oat-latte light mode.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Georgia",
            .counter_font = L"",
            .lcd_radius = 4.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::EditorialPaper,
            .pill_radius = 6.0,
            .card_radius = 4.0,
            .pill_border = 1.0,
        },
        ThemeCatalogMeta{
            .id = "cream-parchment",
            .group = "Editorial & Paper",
            .description = "Classic fine-book cream paper with deep burgundy ink accents, like reading vinyl liner notes by daylight.",
            .tag = "",
            .default_scheme = ColorScheme::Light,
            .title_font = L"Georgia",
            .counter_font = L"",
            .lcd_radius = 4.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::EditorialPaper,
            .pill_radius = 6.0,
            .card_radius = 4.0,
            .pill_border = 1.0,
        },
        ThemeCatalogMeta{
            .id = "terracotta-clay",
            .group = "Editorial & Paper",
            .description = "Warm Mediterranean sandstone and kiln-fired terracotta paper stock with a cozy adobe dusk dark mode.",
            .tag = "",
            .default_scheme = ColorScheme::Light,
            .title_font = L"Georgia",
            .counter_font = L"",
            .lcd_radius = 4.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::EditorialPaper,
            .pill_radius = 6.0,
            .card_radius = 4.0,
            .pill_border = 1.0,
        },

        // --------------------------------------------------------------------
        // Group 4: Hardware & Studio (11 themes)
        // --------------------------------------------------------------------
        ThemeCatalogMeta{
            .id = "rack-01",
            .group = "Hardware & Studio",
            .description = "Machined matte studio-grey hardware faceplate inspired by Dieter Rams hi-fi gear, warm amber dials, and a recessed LCD.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"Cascadia Mono, Consolas",
            .lcd_radius = 4.0,
            .pane_border = 1.5,
            .recessed_lcd = true,
            .material = ThemeMaterial::HardwareRack,
            .pill_radius = 6.0,
            .card_radius = 4.0,
            .pill_border = 1.5,
        },
        ThemeCatalogMeta{
            .id = "studio-deck",
            .group = "Hardware & Studio",
            .description = "Dark anodized DJ console deck with vibrant mint cue LEDs and a recessed track readout built for large libraries.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Text",
            .counter_font = L"Cascadia Mono, Consolas",
            .lcd_radius = 4.0,
            .pane_border = 1.5,
            .recessed_lcd = true,
            .material = ThemeMaterial::HardwareRack,
            .pill_radius = 6.0,
            .card_radius = 5.0,
            .pill_border = 1.5,
        },
        ThemeCatalogMeta{
            .id = "mica-native",
            .group = "Hardware & Studio",
            .description = "Authentic Windows 11 Sun Valley look with live desktop MicaBackdrop, Fluent elevation cards, and system sky-blue accents.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"",
            .counter_font = L"",
            .lcd_radius = 8.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::Mica,
            .pill_radius = 12.0,
            .card_radius = 8.0,
            .pill_border = 1.0,
        },
        ThemeCatalogMeta{
            .id = "prism",
            .group = "Hardware & Studio",
            .description = "Optical album-adaptive theme that harmonizes its atmospheric wash and frosted player rim to match your current cover.",
            .tag = "Adaptive",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"",
            .lcd_radius = 12.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::Atmospheric,
            .pill_radius = 16.0,
            .card_radius = 10.0,
            .pill_border = 1.0,
            .ambient_frost = true,
        },
        ThemeCatalogMeta{
            .id = "teenage-field",
            .group = "Hardware & Studio",
            .description = "Minimalist machined-aluminum field recorder aesthetic inspired by the OP-1, with punchy safety-orange dials and recessed OLED.",
            .tag = "New",
            .default_scheme = ColorScheme::Light,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"Cascadia Mono, Consolas",
            .lcd_radius = 3.0,
            .pane_border = 1.5,
            .recessed_lcd = true,
            .material = ThemeMaterial::HardwareRack,
            .pill_radius = 5.0,
            .card_radius = 4.0,
            .pill_border = 1.5,
        },
        ThemeCatalogMeta{
            .id = "braun-66",
            .group = "Hardware & Studio",
            .description = "Mid-century industrial audio design with warm matte putty-grey panels, crisp machined bevels, and Braun signal-green LEDs.",
            .tag = "",
            .default_scheme = ColorScheme::Light,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"Cascadia Mono, Consolas",
            .lcd_radius = 3.0,
            .pane_border = 1.5,
            .recessed_lcd = true,
            .material = ThemeMaterial::HardwareRack,
            .pill_radius = 5.0,
            .card_radius = 4.0,
            .pill_border = 1.5,
        },
        ThemeCatalogMeta{
            .id = "marantz-champagne",
            .group = "Hardware & Studio",
            .description = "Classic 1970s brushed champagne-gold stereo receiver faceplate lit by the iconic Marantz cyan-blue tuning dial.",
            .tag = "",
            .default_scheme = ColorScheme::Light,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"Cascadia Mono, Consolas",
            .lcd_radius = 4.0,
            .pane_border = 1.5,
            .recessed_lcd = true,
            .material = ThemeMaterial::HardwareRack,
            .pill_radius = 6.0,
            .card_radius = 5.0,
            .pill_border = 1.5,
            .accent_secondary = Rgba8{216, 198, 152, 255},
        },
        ThemeCatalogMeta{
            .id = "ssl-console",
            .group = "Hardware & Studio",
            .description = "British mastering-desk gunmetal panels with crisp channel-strip blue meters, sharp hardware corners, and recessed OLED.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Text",
            .counter_font = L"Cascadia Mono, Consolas",
            .lcd_radius = 3.0,
            .pane_border = 1.5,
            .recessed_lcd = true,
            .material = ThemeMaterial::HardwareRack,
            .pill_radius = 5.0,
            .card_radius = 4.0,
            .pill_border = 1.5,
        },
        ThemeCatalogMeta{
            .id = "neve-cobalt",
            .group = "Hardware & Studio",
            .description = "Legendary Neve 1073 steel-cobalt studio console faceplate paired with warm crimson-coral switch accents.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"Cascadia Mono, Consolas",
            .lcd_radius = 4.0,
            .pane_border = 1.5,
            .recessed_lcd = true,
            .material = ThemeMaterial::HardwareRack,
            .pill_radius = 6.0,
            .card_radius = 5.0,
            .pill_border = 1.5,
            .accent_secondary = Rgba8{88, 146, 214, 255},
        },
        ThemeCatalogMeta{
            .id = "moog-walnut",
            .group = "Hardware & Studio",
            .description = "Warm analog synthesizer walnut wood-grain cabinet paired with brass bevels, glowing amber dials, and serif titles.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Georgia",
            .counter_font = L"Cascadia Mono, Consolas",
            .lcd_radius = 3.0,
            .pane_border = 1.5,
            .recessed_lcd = true,
            .material = ThemeMaterial::HardwareRack,
            .pill_radius = 5.0,
            .card_radius = 4.0,
            .pill_border = 1.5,
            .accent_secondary = Rgba8{186, 128, 68, 255},
        },
        ThemeCatalogMeta{
            .id = "tape-machine-78",
            .group = "Hardware & Studio",
            .description = "Vintage reel-to-reel studio tape deck in brushed titanium with warm backlit VU-meter amber gold and recessed counter.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"Cascadia Mono, Consolas",
            .lcd_radius = 4.0,
            .pane_border = 1.5,
            .recessed_lcd = true,
            .material = ThemeMaterial::HardwareRack,
            .pill_radius = 6.0,
            .card_radius = 5.0,
            .pill_border = 1.5,
        },

        // --------------------------------------------------------------------
        // Group 5: Nature & Atmosphere (11 themes)
        // --------------------------------------------------------------------
        ThemeCatalogMeta{
            .id = "aurora-borealis",
            .group = "Nature & Atmosphere",
            .description = "Deep polar midnight sky with a shimmering emerald-to-violet aurora canopy and frosted glacier player bar.",
            .tag = "New",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"",
            .lcd_radius = 12.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::Atmospheric,
            .pill_radius = 16.0,
            .card_radius = 10.0,
            .pill_border = 1.0,
            .accent_secondary = Rgba8{124, 92, 255, 255},
            .ambient_frost = true,
        },
        ThemeCatalogMeta{
            .id = "sakura-mist",
            .group = "Nature & Atmosphere",
            .description = "Delicate spring cherry-blossom porcelain light mode with soft petal mist and a plum-blossom twilight dark mode.",
            .tag = "",
            .default_scheme = ColorScheme::Light,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"",
            .lcd_radius = 14.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::Atmospheric,
            .pill_radius = 16.0,
            .card_radius = 12.0,
            .pill_border = 1.0,
            .accent_secondary = Rgba8{255, 176, 208, 255},
            .ambient_frost = true,
        },
        ThemeCatalogMeta{
            .id = "deep-ocean",
            .group = "Nature & Atmosphere",
            .description = "Calm abyssal ocean navy with bioluminescent cerulean currents and a breezy seafoam light mode.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"",
            .lcd_radius = 10.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::Atmospheric,
            .pill_radius = 14.0,
            .card_radius = 10.0,
            .pill_border = 1.0,
            .accent_secondary = Rgba8{18, 128, 214, 255},
            .ambient_frost = true,
        },
        ThemeCatalogMeta{
            .id = "emerald-forest",
            .group = "Nature & Atmosphere",
            .description = "Deep evergreen canopy tones with vibrant jade-emerald highlights — rich matte depth, easy on tired eyes.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"",
            .lcd_radius = 8.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::Atmospheric,
            .pill_radius = 10.0,
            .card_radius = 8.0,
            .pill_border = 1.0,
            .accent_secondary = Rgba8{26, 138, 86, 255},
            .ambient_frost = false,
        },
        ThemeCatalogMeta{
            .id = "sunset-boulevard",
            .group = "Nature & Atmosphere",
            .description = "Golden-hour California twilight in warm dusk violet with a glowing coral-tangerine horizon wash.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"",
            .lcd_radius = 12.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::Atmospheric,
            .pill_radius = 14.0,
            .card_radius = 10.0,
            .pill_border = 1.0,
            .accent_secondary = Rgba8{245, 168, 72, 255},
            .ambient_frost = false,
        },
        ThemeCatalogMeta{
            .id = "cyberpunk-2077",
            .group = "Nature & Atmosphere",
            .description = "High-voltage Night City obsidian HUD with razor-sharp 2px corners, electric cyber-yellow rims, and recessed readout.",
            .tag = "New",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"Cascadia Mono, Consolas",
            .lcd_radius = 2.0,
            .pane_border = 1.5,
            .recessed_lcd = true,
            .material = ThemeMaterial::CyberHud,
            .pill_radius = 2.0,
            .card_radius = 2.0,
            .pill_border = 1.5,
            .accent_secondary = Rgba8{0, 240, 255, 255},
        },
        ThemeCatalogMeta{
            .id = "vaporwave-miami",
            .group = "Nature & Atmosphere",
            .description = "Retro pastel-neon twilight violet paired with glowing Miami cyan and magenta atmospheric rims.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"",
            .lcd_radius = 12.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::Atmospheric,
            .pill_radius = 16.0,
            .card_radius = 12.0,
            .pill_border = 1.25,
            .accent_secondary = Rgba8{255, 102, 196, 255},
            .ambient_frost = true,
        },
        ThemeCatalogMeta{
            .id = "lavender-dusk",
            .group = "Nature & Atmosphere",
            .description = "Peaceful twilight indigo-purple with soft periwinkle-lavender highlights and satin evening depth.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"",
            .lcd_radius = 12.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::Atmospheric,
            .pill_radius = 14.0,
            .card_radius = 10.0,
            .pill_border = 1.0,
            .accent_secondary = Rgba8{140, 122, 240, 255},
            .ambient_frost = false,
        },
        ThemeCatalogMeta{
            .id = "arctic-frost",
            .group = "Nature & Atmosphere",
            .description = "Crisp snow-and-ice crystal light mode with frosted glacial player glass and a serene winter-night dark mode.",
            .tag = "",
            .default_scheme = ColorScheme::Light,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"",
            .lcd_radius = 10.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::Atmospheric,
            .pill_radius = 14.0,
            .card_radius = 8.0,
            .pill_border = 1.0,
            .accent_secondary = Rgba8{148, 214, 255, 255},
            .ambient_frost = true,
        },
        ThemeCatalogMeta{
            .id = "amber-desert",
            .group = "Nature & Atmosphere",
            .description = "Sun-baked desert canyon night palette with warm glowing amber-ochre horizons and sunlit sandstone light mode.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"",
            .lcd_radius = 8.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::Atmospheric,
            .pill_radius = 10.0,
            .card_radius = 8.0,
            .pill_border = 1.0,
            .accent_secondary = Rgba8{214, 114, 42, 255},
            .ambient_frost = false,
        },
        ThemeCatalogMeta{
            .id = "copper-oxide",
            .group = "Nature & Atmosphere",
            .description = "Architectural dark weathered copper-bronze panels paired with striking oxidized verdigris patina-teal highlights.",
            .tag = "",
            .default_scheme = ColorScheme::Dark,
            .title_font = L"Segoe UI Variable Display",
            .counter_font = L"",
            .lcd_radius = 6.0,
            .pane_border = 1.0,
            .recessed_lcd = false,
            .material = ThemeMaterial::Atmospheric,
            .pill_radius = 8.0,
            .card_radius = 6.0,
            .pill_border = 1.25,
            .accent_secondary = Rgba8{196, 126, 78, 255},
            .ambient_frost = false,
        },
    };
        // Sculpt authentic, borderless shape families across all 56 themes (zero palette color changes):
        // remove uniform 1px wireframe outlines and differentiate corner geometry cleanly by material family.
        for (auto& m : list) {
            m.pane_border = 0.0;
            switch (m.material) {
                case ThemeMaterial::LiquidGlass:
                    m.card_radius = 16.0;
                    m.pill_radius = 26.0;
                    m.lcd_radius = 16.0;
                    m.pill_border = 1.0;
                    break;
                case ThemeMaterial::CinemaVelvet:
                case ThemeMaterial::PureOled:
                    m.card_radius = 12.0;
                    m.pill_radius = 22.0;
                    m.lcd_radius = 12.0;
                    m.pill_border = 0.0;
                    break;
                case ThemeMaterial::Atmospheric:
                    m.card_radius = 14.0;
                    m.pill_radius = 22.0;
                    m.lcd_radius = 14.0;
                    m.pill_border = 0.0;
                    break;
                case ThemeMaterial::EditorialPaper:
                    m.card_radius = 4.0;
                    m.pill_radius = 6.0;
                    m.lcd_radius = 4.0;
                    m.pill_border = 0.0;
                    break;
                case ThemeMaterial::HardwareRack:
                case ThemeMaterial::StealthMatte:
                    m.card_radius = 3.0;
                    m.pill_radius = 5.0;
                    m.lcd_radius = 3.0;
                    m.pill_border = 1.0;
                    break;
                case ThemeMaterial::CyberHud:
                    m.card_radius = 2.0;
                    m.pill_radius = 4.0;
                    m.lcd_radius = 2.0;
                    m.pill_border = 0.0;
                    break;
                case ThemeMaterial::Mica:
                    m.card_radius = 8.0;
                    m.pill_radius = 20.0;
                    m.lcd_radius = 10.0;
                    m.pill_border = 0.0;
                    break;
                case ThemeMaterial::EditorMatte:
                default:
                    m.card_radius = 10.0;
                    m.pill_radius = 18.0;
                    m.lcd_radius = 10.0;
                    m.pill_border = 0.0;
                    break;
            }
            // Keep UI copy free of em dashes.
            const std::string em_dash = "\xE2\x80\x94";
            for (std::size_t pos = m.description.find(em_dash); pos != std::string::npos;
                 pos = m.description.find(em_dash, pos)) {
                m.description.replace(pos, em_dash.size(), "-");
            }
        }
        return list;
    }();
    return kMeta;
}

const ThemeCatalogMeta* find_flagship_theme_meta(std::string_view id) noexcept {
    const auto& meta = flagship_theme_catalog_meta();
    for (const auto& entry : meta) {
        if (entry.id == id) {
            return &entry;
        }
    }
    return nullptr;
}

} // namespace betteram::core
