#include "betteram/core/custom_theme_importer.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <initializer_list>
#include <optional>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace betteram::core {

namespace {

std::string trim_ascii(std::string_view sv) {
    std::size_t start = 0;
    while (start < sv.size() && std::isspace(static_cast<unsigned char>(sv[start])) != 0) {
        ++start;
    }
    std::size_t end = sv.size();
    while (end > start && std::isspace(static_cast<unsigned char>(sv[end - 1u])) != 0) {
        --end;
    }
    return std::string(sv.substr(start, end - start));
}

std::string to_lower_ascii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char ch : sv) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

std::string strip_utf8_bom(std::string_view sv) {
    if (sv.size() >= 3u &&
        static_cast<unsigned char>(sv[0]) == 0xEFu &&
        static_cast<unsigned char>(sv[1]) == 0xBBu &&
        static_cast<unsigned char>(sv[2]) == 0xBFu) {
        sv.remove_prefix(3u);
    }
    return std::string(sv);
}

std::string strip_quotes(std::string_view sv) {
    std::string s = trim_ascii(sv);
    if (s.size() >= 2u &&
        ((s.front() == '"' && s.back() == '"') || (s.front() == '\'' && s.back() == '\''))) {
        return s.substr(1u, s.size() - 2u);
    }
    return s;
}

std::string slugify(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    bool prev_dash = false;
    for (char ch : sv) {
        const auto u = static_cast<unsigned char>(ch);
        if (std::isalnum(u) != 0) {
            out.push_back(static_cast<char>(std::tolower(u)));
            prev_dash = false;
        } else if (!out.empty() && !prev_dash) {
            out.push_back('-');
            prev_dash = true;
        }
    }
    while (!out.empty() && out.back() == '-') {
        out.pop_back();
    }
    return out;
}

std::string prettify_name(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    bool cap_next = true;
    for (char ch : sv) {
        const auto u = static_cast<unsigned char>(ch);
        if (ch == '-' || ch == '_' || ch == '.') {
            if (!out.empty() && out.back() != ' ') {
                out.push_back(' ');
            }
            cap_next = true;
        } else if (std::isspace(u) != 0) {
            if (!out.empty() && out.back() != ' ') {
                out.push_back(' ');
            }
            cap_next = true;
        } else {
            out.push_back(cap_next ? static_cast<char>(std::toupper(u)) : ch);
            cap_next = false;
        }
    }
    return trim_ascii(out);
}

std::string stem_from_source(std::string_view source_name) {
    const std::filesystem::path p(source_name);
    const std::string stem = p.stem().string();
    return stem.empty() ? std::string("custom-theme") : stem;
}

// Strips trailing CSS "!important" suffix (case-insensitive).
std::string strip_css_important(std::string_view sv) {
    std::string s = trim_ascii(sv);
    const std::string low = to_lower_ascii(s);
    const std::size_t pos = low.rfind("!important");
    if (pos != std::string::npos && pos + 10u == low.size()) {
        s = trim_ascii(std::string_view(s).substr(0u, pos));
    }
    return s;
}

// Strips inline INI comment (';' anywhere, or '#' preceded by whitespace after the value starts,
// so leading '#RRGGBB' hex colors after '=' are preserved).
std::string strip_ini_inline_comment(std::string_view raw_sv) {
    const std::string trimmed = trim_ascii(raw_sv);
    const std::string_view sv = trimmed;
    bool in_quotes = false;
    char quote_char = '\0';
    for (std::size_t i = 0; i < sv.size(); ++i) {
        const char ch = sv[i];
        if (in_quotes) {
            if (ch == quote_char) {
                in_quotes = false;
            }
            continue;
        }
        if (ch == '"' || ch == '\'') {
            in_quotes = true;
            quote_char = ch;
            continue;
        }
        if (ch == ';') {
            return trim_ascii(sv.substr(0u, i));
        }
        if (ch == '#' && i > 0u && std::isspace(static_cast<unsigned char>(sv[i - 1u])) != 0) {
            return trim_ascii(sv.substr(0u, i));
        }
    }
    return trimmed;
}

std::optional<Rgba8> parse_rgb_function(std::string_view sv) {
    const std::string low = to_lower_ascii(sv);
    const bool is_rgba = low.rfind("rgba(", 0u) == 0u;
    const bool is_rgb = !is_rgba && low.rfind("rgb(", 0u) == 0u;
    if ((!is_rgb && !is_rgba) || low.back() != ')') {
        return std::nullopt;
    }
    const std::size_t prefix_len = is_rgba ? 5u : 4u;
    std::string inner = low.substr(prefix_len, low.size() - prefix_len - 1u);
    for (char& ch : inner) {
        if (ch == ',' || ch == '/') {
            ch = ' ';
        }
    }
    std::istringstream iss(inner);
    std::vector<double> vals;
    double v = 0.0;
    while (iss >> v) {
        vals.push_back(v);
    }
    if (vals.size() < 3u || vals.size() > 4u) {
        return std::nullopt;
    }
    auto clamp_u8 = [](double x) noexcept -> std::uint8_t {
        return static_cast<std::uint8_t>(std::lround(std::clamp(x, 0.0, 255.0)));
    };
    std::uint8_t a = 255u;
    if (vals.size() == 4u) {
        const double av = vals[3];
        a = (av <= 1.0)
                ? static_cast<std::uint8_t>(std::lround(std::clamp(av, 0.0, 1.0) * 255.0))
                : clamp_u8(av);
    }
    return Rgba8{clamp_u8(vals[0]), clamp_u8(vals[1]), clamp_u8(vals[2]), a};
}

// Parses #RGB, RGB, #RRGGBB, RRGGBB, #RRGGBBAA, RRGGBBAA, rgb(...), rgba(...).
std::optional<Rgba8> parse_flexible_color(std::string_view raw) {
    const std::string cleaned = strip_quotes(strip_css_important(raw));
    if (cleaned.empty()) {
        return std::nullopt;
    }
    if (cleaned.size() >= 10u &&
        (cleaned[0] == 'r' || cleaned[0] == 'R') &&
        (cleaned[1] == 'g' || cleaned[1] == 'G')) {
        return parse_rgb_function(cleaned);
    }

    std::string_view hex = cleaned;
    if (!hex.empty() && hex.front() == '#') {
        hex.remove_prefix(1u);
    }
    if (hex.size() == 3u) {
        std::string expanded;
        expanded.reserve(6u);
        for (char c : hex) {
            expanded.push_back(c);
            expanded.push_back(c);
        }
        return parse_hex_rgba(expanded);
    }
    if (hex.size() == 4u) {
        std::string expanded;
        expanded.reserve(8u);
        for (char c : hex) {
            expanded.push_back(c);
            expanded.push_back(c);
        }
        return parse_hex_rgba(expanded);
    }
    return parse_hex_rgba(hex);
}

ColorScheme detect_scheme_from_canvas(Rgba8 canvas) noexcept {
    // sRGB relative luminance >= 0.35 corresponds cleanly to light themes (OKLCH L >= ~0.66).
    return (relative_luminance(canvas) >= 0.35) ? ColorScheme::Light : ColorScheme::Dark;
}

std::optional<ColorScheme> parse_mode_string(std::string_view mode) {
    const std::string low = to_lower_ascii(strip_quotes(mode));
    if (low == "dark" || low == "night") {
        return ColorScheme::Dark;
    }
    if (low == "light" || low == "day") {
        return ColorScheme::Light;
    }
    return std::nullopt;
}

struct PaletteInputs {
    std::optional<Rgba8> canvas;
    std::optional<Rgba8> surface;
    std::optional<Rgba8> elevated;
    std::optional<Rgba8> hairline;
    std::optional<Rgba8> text;
    std::optional<Rgba8> subtext;
    std::optional<Rgba8> accent;

    // Optional Spicetify / extended semantic roles
    std::optional<Rgba8> player;
    std::optional<Rgba8> sidebar;
    std::optional<Rgba8> card;
    std::optional<Rgba8> shadow;
    std::optional<Rgba8> selected_row;
    std::optional<Rgba8> button;
    std::optional<Rgba8> button_active;
    std::optional<Rgba8> notification;

    [[nodiscard]] bool has_any_color() const noexcept {
        return canvas.has_value() || surface.has_value() || elevated.has_value() ||
               hairline.has_value() || text.has_value() || subtext.has_value() ||
               accent.has_value() || player.has_value() || sidebar.has_value() ||
               card.has_value() || shadow.has_value() || selected_row.has_value() ||
               button.has_value() || button_active.has_value() || notification.has_value();
    }
};

Oklch shift_lightness(Oklch base, double delta_l) noexcept {
    base.l = std::clamp(base.l + delta_l, 0.0, 1.0);
    return base;
}

std::unordered_map<std::string, TokenExpr> build_scheme_tokens(
    const PaletteInputs& p,
    ColorScheme scheme) {
    const bool is_light = (scheme == ColorScheme::Light);

    const Oklch fallback_canvas = is_light
                                      ? Oklch{0.955, 0.008, 250.0, 1.0}
                                      : Oklch{0.145, 0.012, 250.0, 1.0};
    const Oklch fallback_accent = is_light
                                      ? Oklch{0.480, 0.165, 14.0, 1.0}
                                      : Oklch{0.675, 0.185, 14.0, 1.0};
    const Oklch fallback_ink = is_light
                                   ? Oklch{0.195, 0.010, 250.0, 1.0}
                                   : Oklch{0.965, 0.008, 250.0, 1.0};
    const Oklch fallback_sub = is_light
                                   ? Oklch{0.440, 0.015, 250.0, 1.0}
                                   : Oklch{0.745, 0.018, 250.0, 1.0};

    const Oklch canvas = p.canvas ? rgba8_to_oklch(*p.canvas)
                                  : (p.player ? rgba8_to_oklch(*p.player)
                                              : (p.sidebar ? rgba8_to_oklch(*p.sidebar) : fallback_canvas));

    Oklch surface = p.surface ? rgba8_to_oklch(*p.surface)
                              : (p.sidebar ? rgba8_to_oklch(*p.sidebar)
                                           : (p.player ? rgba8_to_oklch(*p.player)
                                                       : shift_lightness(canvas, is_light ? 0.028 : 0.055)));

    Oklch elevated = p.elevated ? rgba8_to_oklch(*p.elevated)
                                : (p.card ? rgba8_to_oklch(*p.card)
                                          : (p.player ? rgba8_to_oklch(*p.player)
                                                      : shift_lightness(surface, is_light ? 0.025 : 0.065)));

    const Oklch ink_raw = p.text ? rgba8_to_oklch(*p.text) : fallback_ink;
    const Oklch sub_raw = p.subtext ? rgba8_to_oklch(*p.subtext)
                                    : (p.text ? mix_oklch(ink_raw, canvas, 0.34) : fallback_sub);

    const Oklch accent_raw = p.accent
                                 ? rgba8_to_oklch(*p.accent)
                                 : (p.button_active
                                        ? rgba8_to_oklch(*p.button_active)
                                        : (p.button
                                               ? rgba8_to_oklch(*p.button)
                                               : (p.notification ? rgba8_to_oklch(*p.notification)
                                                                 : fallback_accent)));

    Oklch hairline{};
    if (p.hairline) {
        hairline = rgba8_to_oklch(*p.hairline);
    } else if (p.selected_row) {
        hairline = mix_oklch(elevated, rgba8_to_oklch(*p.selected_row), 0.55);
    } else if (p.shadow) {
        hairline = mix_oklch(elevated, rgba8_to_oklch(*p.shadow), 0.45);
    } else {
        hairline = mix_oklch(elevated, ink_raw, 0.18);
    }

    // Ensure opaque alpha on structural surfaces so WinUI brushes never render invisible.
    surface.alpha = 1.0;
    elevated.alpha = 1.0;
    hairline.alpha = 1.0;

    std::unordered_map<std::string, TokenExpr> tokens = {
        {"canvas", TokenLiteral{Oklch{canvas.l, canvas.c, canvas.h, 1.0}}},
        {"surface", TokenLiteral{surface}},
        {"elevated", TokenLiteral{elevated}},
        {"hairline", TokenLiteral{hairline}},
        {"ink.primary.raw", TokenLiteral{Oklch{ink_raw.l, ink_raw.c, ink_raw.h, 1.0}}},
        {"ink.secondary.raw", TokenLiteral{Oklch{sub_raw.l, sub_raw.c, sub_raw.h, 1.0}}},
        {"accent.raw", TokenLiteral{Oklch{accent_raw.l, accent_raw.c, accent_raw.h, 1.0}}},
        // WCAG AA (>= 4.5:1) automatic contrast guards — mathematically guaranteed for every sRGB background.
        {"ink.primary", TokenContrastGuard{"ink.primary.raw", "canvas", 4.5}},
        {"ink.secondary", TokenContrastGuard{"ink.secondary.raw", "canvas", 4.5}},
        {"ink.on_surface", TokenContrastGuard{"ink.primary.raw", "surface", 4.5}},
        {"ink.subtitle_on_surface", TokenContrastGuard{"ink.secondary.raw", "surface", 4.5}},
        {"accent.ink", TokenContrastGuard{"accent.raw", "surface", 4.5}},
    };

    auto add_optional = [&](const char* key, const std::optional<Rgba8>& color) {
        if (color.has_value()) {
            tokens.emplace(key, TokenLiteral{rgba8_to_oklch(*color)});
        }
    };
    add_optional("spicetify.player", p.player);
    add_optional("spicetify.sidebar", p.sidebar);
    add_optional("spicetify.card", p.card);
    add_optional("spicetify.shadow", p.shadow);
    add_optional("spicetify.selected_row", p.selected_row);
    add_optional("spicetify.button", p.button);
    add_optional("spicetify.button_active", p.button_active);
    add_optional("spicetify.notification", p.notification);

    return tokens;
}

// Synthesizes a harmonious opposite-polarity palette preserving hue identity in OKLCH.
PaletteInputs synthesize_companion_palette(const PaletteInputs& src, ColorScheme target_scheme) noexcept {
    const bool to_light = (target_scheme == ColorScheme::Light);

    const Oklch src_canvas = src.canvas ? rgba8_to_oklch(*src.canvas)
                                        : Oklch{to_light ? 0.16 : 0.95, 0.012, 250.0, 1.0};
    const Oklch src_accent = src.accent
                                 ? rgba8_to_oklch(*src.accent)
                                 : (src.button_active
                                        ? rgba8_to_oklch(*src.button_active)
                                        : (src.button ? rgba8_to_oklch(*src.button)
                                                      : Oklch{0.62, 0.16, 250.0, 1.0}));

    const double tint_c = std::min(src_canvas.c, to_light ? 0.014 : 0.018);
    const double tint_h = (src_canvas.c > 0.004) ? src_canvas.h : src_accent.h;

    const Oklch comp_canvas = to_light ? Oklch{0.945, tint_c, tint_h, 1.0} : Oklch{0.140, tint_c, tint_h, 1.0};
    const Oklch comp_surface = to_light ? Oklch{0.975, tint_c * 0.75, tint_h, 1.0} : Oklch{0.195, tint_c * 1.15, tint_h, 1.0};
    const Oklch comp_elevated = to_light ? Oklch{0.995, tint_c * 0.45, tint_h, 1.0} : Oklch{0.255, tint_c * 1.25, tint_h, 1.0};
    const Oklch comp_hairline = to_light ? Oklch{0.855, tint_c * 1.1, tint_h, 1.0} : Oklch{0.345, tint_c * 1.35, tint_h, 1.0};
    const Oklch comp_text = to_light ? Oklch{0.190, tint_c * 0.9, tint_h, 1.0} : Oklch{0.960, tint_c * 0.6, tint_h, 1.0};
    const Oklch comp_sub = to_light ? Oklch{0.430, tint_c * 1.1, tint_h, 1.0} : Oklch{0.740, tint_c * 1.0, tint_h, 1.0};
    const Oklch comp_accent = to_light
                                  ? Oklch{std::clamp(src_accent.l, 0.36, 0.50), std::clamp(src_accent.c, 0.06, 0.18), src_accent.h, 1.0}
                                  : Oklch{std::clamp(src_accent.l, 0.64, 0.78), std::clamp(src_accent.c, 0.06, 0.20), src_accent.h, 1.0};

    PaletteInputs out{};
    out.canvas = oklch_to_rgba8(comp_canvas);
    out.surface = oklch_to_rgba8(comp_surface);
    out.elevated = oklch_to_rgba8(comp_elevated);
    out.hairline = oklch_to_rgba8(comp_hairline);
    out.text = oklch_to_rgba8(comp_text);
    out.subtext = oklch_to_rgba8(comp_sub);
    out.accent = oklch_to_rgba8(comp_accent);
    return out;
}

ImportedThemeResult finalize_imported_theme(
    std::string id,
    std::string name,
    std::string description,
    std::string version,
    ThemeSourceFormat format,
    ColorScheme default_scheme,
    const PaletteInputs& dark_palette,
    const PaletteInputs& light_palette,
    std::vector<std::string> warnings,
    std::filesystem::path source_path = {}) {
    ImportedThemeResult res{};
    res.format = format;
    res.default_scheme = default_scheme;
    res.source_path = std::move(source_path);
    res.warnings = std::move(warnings);

    std::string clean_id = slugify(id);
    if (clean_id.empty()) {
        clean_id = slugify(name);
    }
    if (clean_id.empty()) {
        clean_id = "custom-theme";
    }

    std::string clean_name = trim_ascii(name);
    if (clean_name.empty()) {
        clean_name = prettify_name(clean_id);
    }

    res.spec.id = clean_id;
    res.spec.name = clean_name;
    res.spec.version = version.empty() ? "1.0.0" : std::move(version);
    res.spec.dials = LivelinessDials{.energy = 2, .rhythm = 2, .motion = 1};
    res.spec.glass_surfaces = 0;
    res.spec.glow_accents = 1;
    res.spec.dark_tokens = build_scheme_tokens(dark_palette, ColorScheme::Dark);
    res.spec.light_tokens = build_scheme_tokens(light_palette, ColorScheme::Light);
    res.spec.contrast_checks = {
        {"ink.primary", "canvas", 4.5},
        {"ink.secondary", "canvas", 4.5},
        {"ink.on_surface", "surface", 4.5},
        {"ink.subtitle_on_surface", "surface", 4.5},
        {"accent.ink", "surface", 4.5},
    };

    const char* tag_str = "Custom";
    const char* default_desc = "Custom imported theme with automatic WCAG AA contrast verification.";
    switch (format) {
        case ThemeSourceFormat::SpicetifyIni:
            tag_str = "Spicetify";
            default_desc = "Imported from Spicetify color.ini with OKLCH mapping and WCAG AA contrast protection.";
            break;
        case ThemeSourceFormat::BetterAMJson:
            tag_str = "JSON";
            default_desc = "Custom BetterAM JSON palette theme with WCAG AA contrast protection.";
            break;
        case ThemeSourceFormat::CssVariables:
            tag_str = "CSS";
            default_desc = "Imported from CSS :root custom properties with WCAG AA contrast protection.";
            break;
    }

    res.meta.id = res.spec.id;
    res.meta.group = "Imported";
    res.meta.description = description.empty() ? default_desc : std::move(description);
    res.meta.tag = tag_str;
    res.meta.default_scheme = default_scheme;
    res.meta.title_font = L"Segoe UI Variable Display";
    res.meta.counter_font = L"Cascadia Mono";
    res.meta.lcd_radius = 8.0;
    res.meta.pane_border = 1.0;
    res.meta.recessed_lcd = false;

    const CompileResult dark_res = compile_theme(res.spec, ColorScheme::Dark, std::nullopt, 1u);
    if (dark_res.ok()) {
        res.compiled_dark = dark_res.snapshot;
    } else {
        for (const auto& err : dark_res.errors) {
            res.errors.push_back("Dark compile: " + err);
        }
    }

    const CompileResult light_res = compile_theme(res.spec, ColorScheme::Light, std::nullopt, 1u);
    if (light_res.ok()) {
        res.compiled_light = light_res.snapshot;
    } else {
        for (const auto& err : light_res.errors) {
            res.errors.push_back("Light compile: " + err);
        }
    }

    return res;
}

std::string read_file_to_string(const std::filesystem::path& path, std::string& error_out) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        error_out = "Unable to open theme file: " + path.string();
        return {};
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    if (ifs.bad()) {
        error_out = "Failed while reading theme file: " + path.string();
        return {};
    }
    return oss.str();
}

void apply_json_palette_fields(
    const nlohmann::json& obj,
    PaletteInputs& pal,
    std::vector<std::string>& warnings,
    std::string_view prefix) {
    if (!obj.is_object()) {
        return;
    }
    auto read_color = [&](std::initializer_list<const char*> keys, std::optional<Rgba8>& target) {
        for (const char* k : keys) {
            const auto it = obj.find(k);
            if (it == obj.end() || it->is_null()) {
                continue;
            }
            if (!it->is_string()) {
                warnings.push_back(std::string(prefix) + "field '" + k + "' is not a color string");
                continue;
            }
            const auto parsed = parse_flexible_color(it->get_ref<const std::string&>());
            if (parsed.has_value()) {
                target = parsed;
                return;
            }
            warnings.push_back(std::string(prefix) + "invalid color for '" + k + "': " + it->get<std::string>());
        }
    };

    read_color({"canvas", "background", "bg", "main"}, pal.canvas);
    read_color({"surface", "sidebar", "panel"}, pal.surface);
    read_color({"elevated", "card", "surface_elevated"}, pal.elevated);
    read_color({"border", "hairline", "divider"}, pal.hairline);
    read_color({"text", "ink", "foreground", "fg", "ink_primary"}, pal.text);
    read_color({"subtext", "secondary_text", "muted", "ink_secondary"}, pal.subtext);
    read_color({"accent", "primary", "highlight"}, pal.accent);
    read_color({"player"}, pal.player);
    read_color({"shadow"}, pal.shadow);
    read_color({"notification"}, pal.notification);
}

std::string strip_css_comments(std::string_view css) {
    std::string out;
    out.reserve(css.size());
    std::size_t i = 0;
    while (i < css.size()) {
        if (i + 1u < css.size() && css[i] == '/' && css[i + 1u] == '*') {
            i += 2u;
            while (i + 1u < css.size() && !(css[i] == '*' && css[i + 1u] == '/')) {
                ++i;
            }
            if (i + 1u < css.size()) {
                i += 2u;
            } else {
                break;
            }
        } else {
            out.push_back(css[i]);
            ++i;
        }
    }
    return out;
}

std::string env_var_string(const char* name) {
#ifdef _MSC_VER
    char* buf = nullptr;
    std::size_t len = 0u;
    if (_dupenv_s(&buf, &len, name) != 0 || buf == nullptr) {
        return {};
    }
    std::string out(buf);
    std::free(buf);
    return out;
#else
    const char* val = std::getenv(name);
    return (val != nullptr) ? std::string(val) : std::string{};
#endif
}

std::string sanitize_filename(std::string_view raw_name) {
    std::string out;
    out.reserve(raw_name.size());
    for (char ch : raw_name) {
        const auto u = static_cast<unsigned char>(ch);
        if (std::isalnum(u) != 0 || ch == '-' || ch == '_' || ch == '.') {
            out.push_back(ch);
        } else if (ch == ' ') {
            out.push_back('-');
        }
    }
    while (!out.empty() && out.front() == '.') {
        out.erase(out.begin());
    }
    return out;
}

} // namespace

std::filesystem::path default_user_themes_dir() {
    std::string home = env_var_string("USERPROFILE");
    if (home.empty()) {
        home = env_var_string("HOME");
    }
    if (home.empty()) {
        return std::filesystem::path(".betteram") / "themes";
    }
    return std::filesystem::path(home) / ".betteram" / "themes";
}

std::vector<ImportedThemeResult> parse_spicetify_color_ini(
    std::string_view ini_text,
    std::string_view source_name) {
    const std::string clean_text = strip_utf8_bom(ini_text);
    const std::string base_stem = stem_from_source(source_name);
    const std::string base_slug = slugify(base_stem);
    const bool generic_file = (base_slug == "color" || base_slug == "colors" || base_slug == "spicetify");

    struct IniSection {
        std::string name;
        std::vector<std::pair<std::string, std::string>> entries;
    };

    std::vector<IniSection> sections;
    IniSection* current = nullptr;

    std::istringstream iss(clean_text);
    std::string raw_line;
    while (std::getline(iss, raw_line)) {
        if (!raw_line.empty() && raw_line.back() == '\r') {
            raw_line.pop_back();
        }
        const std::string trimmed = trim_ascii(raw_line);
        if (trimmed.empty() || trimmed.front() == ';' || trimmed.front() == '#') {
            continue;
        }
        if (trimmed.front() == '[') {
            const std::size_t close = trimmed.find(']');
            if (close != std::string::npos && close > 1u) {
                const std::string sec_name = trim_ascii(std::string_view(trimmed).substr(1u, close - 1u));
                if (!sec_name.empty()) {
                    sections.push_back(IniSection{sec_name, {}});
                    current = &sections.back();
                }
            }
            continue;
        }
        const std::size_t eq = trimmed.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        if (current == nullptr) {
            sections.push_back(IniSection{"Default", {}});
            current = &sections.back();
        }
        const std::string key = to_lower_ascii(trim_ascii(std::string_view(trimmed).substr(0u, eq)));
        const std::string val = strip_ini_inline_comment(std::string_view(trimmed).substr(eq + 1u));
        if (!key.empty()) {
            current->entries.emplace_back(key, val);
        }
    }

    std::vector<ImportedThemeResult> results;
    results.reserve(sections.size());

    for (const auto& sec : sections) {
        PaletteInputs pal{};
        std::vector<std::string> warnings;

        for (const auto& [raw_key, val] : sec.entries) {
            // Normalize underscores to dashes so both selected_row and selected-row match.
            std::string key = raw_key;
            std::replace(key.begin(), key.end(), '_', '-');

            const auto color = parse_flexible_color(val);
            if (!color.has_value()) {
                if (!val.empty()) {
                    warnings.push_back("Section [" + sec.name + "]: ignored invalid color for '" + raw_key + "' (" + val + ")");
                }
                continue;
            }

            if (key == "main") {
                pal.canvas = color;
            } else if (key == "sidebar") {
                pal.sidebar = color;
                if (!pal.surface.has_value()) {
                    pal.surface = color;
                }
            } else if (key == "player") {
                pal.player = color;
                if (!pal.surface.has_value()) {
                    pal.surface = color;
                }
            } else if (key == "card") {
                pal.card = color;
                pal.elevated = color;
            } else if (key == "shadow") {
                pal.shadow = color;
            } else if (key == "selected-row" || key == "tab-active") {
                pal.selected_row = color;
                if (!pal.hairline.has_value()) {
                    pal.hairline = color;
                }
            } else if (key == "button") {
                pal.button = color;
                if (!pal.accent.has_value()) {
                    pal.accent = color;
                }
            } else if (key == "button-active") {
                pal.button_active = color;
                pal.accent = color;
            } else if (key == "accent") {
                pal.accent = color;
            } else if (key == "text") {
                pal.text = color;
            } else if (key == "subtext") {
                pal.subtext = color;
            } else if (key == "notification") {
                pal.notification = color;
                if (!pal.accent.has_value()) {
                    pal.accent = color;
                }
            } else if (key == "misc" && !pal.subtext.has_value()) {
                pal.subtext = color;
            } else if (key == "main-elevated" && !pal.elevated.has_value()) {
                pal.elevated = color;
            }
        }

        if (!pal.has_any_color()) {
            warnings.push_back("Section [" + sec.name + "] contained no valid hex colors; skipped");
            continue;
        }

        // Prefer player as surface when sidebar is pure black/identical to canvas or missing.
        if (pal.player.has_value() && pal.sidebar.has_value() && pal.canvas.has_value()) {
            if (*pal.sidebar == *pal.canvas && *pal.player != *pal.canvas) {
                pal.surface = pal.player;
            }
        }

        const Rgba8 ref_canvas = pal.canvas.value_or(
            pal.player.value_or(pal.sidebar.value_or(Rgba8{18, 18, 18, 255})));
        const ColorScheme detected = detect_scheme_from_canvas(ref_canvas);

        const PaletteInputs dark_pal =
            (detected == ColorScheme::Dark) ? pal : synthesize_companion_palette(pal, ColorScheme::Dark);
        const PaletteInputs light_pal =
            (detected == ColorScheme::Light) ? pal : synthesize_companion_palette(pal, ColorScheme::Light);

        const std::string sec_slug = slugify(sec.name);
        std::string theme_id = generic_file
                                   ? ("spicetify-" + (sec_slug.empty() ? std::string("scheme") : sec_slug))
                                   : (base_slug + "-" + (sec_slug.empty() ? std::string("scheme") : sec_slug));
        std::string theme_name = generic_file
                                     ? prettify_name(sec.name)
                                     : (prettify_name(base_stem) + " — " + prettify_name(sec.name));
        std::string desc = "Spicetify color.ini scheme [" + sec.name + "] mapped to OKLCH with WCAG AA contrast enforcement.";

        results.push_back(finalize_imported_theme(
            std::move(theme_id),
            std::move(theme_name),
            std::move(desc),
            "1.0.0",
            ThemeSourceFormat::SpicetifyIni,
            detected,
            dark_pal,
            light_pal,
            std::move(warnings)));
    }

    if (results.empty()) {
        ImportedThemeResult err{};
        err.format = ThemeSourceFormat::SpicetifyIni;
        err.errors.push_back("No valid Spicetify [Section] palettes found in " + std::string(source_name));
        results.push_back(std::move(err));
    }

    return results;
}

ImportedThemeResult parse_custom_theme_json(
    std::string_view json_text,
    std::string_view source_name) {
    const std::string clean_text = strip_utf8_bom(json_text);
    const std::string fallback_stem = stem_from_source(source_name);

    nlohmann::json doc;
    try {
        doc = nlohmann::json::parse(clean_text.begin(), clean_text.end());
    } catch (const std::exception& ex) {
        ImportedThemeResult err{};
        err.format = ThemeSourceFormat::BetterAMJson;
        err.errors.push_back(std::string("JSON parse error: ") + ex.what());
        return err;
    }

    if (!doc.is_object()) {
        ImportedThemeResult err{};
        err.format = ThemeSourceFormat::BetterAMJson;
        err.errors.push_back("Theme JSON root must be an object");
        return err;
    }

    auto read_str = [&](const char* key) -> std::string {
        const auto it = doc.find(key);
        if (it != doc.end() && it->is_string()) {
            return trim_ascii(it->get_ref<const std::string&>());
        }
        return {};
    };

    const std::string id = read_str("id");
    const std::string name = read_str("name");
    const std::string description = read_str("description");
    const std::string version = read_str("version");
    const std::string mode_str = !read_str("mode").empty() ? read_str("mode") : read_str("scheme");

    std::vector<std::string> warnings;
    PaletteInputs root_pal{};
    apply_json_palette_fields(doc, root_pal, warnings, "");

    PaletteInputs dark_pal = root_pal;
    PaletteInputs light_pal = root_pal;
    bool has_explicit_dark = false;
    bool has_explicit_light = false;

    if (const auto it = doc.find("dark"); it != doc.end() && it->is_object()) {
        apply_json_palette_fields(*it, dark_pal, warnings, "dark.");
        has_explicit_dark = dark_pal.has_any_color();
    }
    if (const auto it = doc.find("light"); it != doc.end() && it->is_object()) {
        apply_json_palette_fields(*it, light_pal, warnings, "light.");
        has_explicit_light = light_pal.has_any_color();
    }

    if (!root_pal.has_any_color() && !has_explicit_dark && !has_explicit_light) {
        ImportedThemeResult err{};
        err.format = ThemeSourceFormat::BetterAMJson;
        err.warnings = std::move(warnings);
        err.errors.push_back("Theme JSON defines no valid color overrides (expected accent/canvas/surface/text/border)");
        return err;
    }

    std::optional<ColorScheme> explicit_mode = parse_mode_string(mode_str);
    ColorScheme default_scheme = ColorScheme::Dark;
    if (explicit_mode.has_value()) {
        default_scheme = *explicit_mode;
    } else if (root_pal.canvas.has_value()) {
        default_scheme = detect_scheme_from_canvas(*root_pal.canvas);
    } else if (has_explicit_light && !has_explicit_dark) {
        default_scheme = ColorScheme::Light;
    } else {
        default_scheme = ColorScheme::Dark;
    }

    if (!has_explicit_dark && !has_explicit_light) {
        if (default_scheme == ColorScheme::Dark) {
            dark_pal = root_pal;
            light_pal = synthesize_companion_palette(root_pal, ColorScheme::Light);
        } else {
            light_pal = root_pal;
            dark_pal = synthesize_companion_palette(root_pal, ColorScheme::Dark);
        }
    } else if (has_explicit_dark && !has_explicit_light) {
        light_pal = synthesize_companion_palette(dark_pal, ColorScheme::Light);
    } else if (!has_explicit_dark && has_explicit_light) {
        dark_pal = synthesize_companion_palette(light_pal, ColorScheme::Dark);
    }

    return finalize_imported_theme(
        id.empty() ? fallback_stem : id,
        name.empty() ? prettify_name(id.empty() ? fallback_stem : id) : name,
        description,
        version,
        ThemeSourceFormat::BetterAMJson,
        default_scheme,
        dark_pal,
        light_pal,
        std::move(warnings));
}

ImportedThemeResult parse_custom_theme_css(
    std::string_view css_text,
    std::string_view source_name) {
    const std::string stripped = strip_css_comments(strip_utf8_bom(css_text));
    const std::string fallback_stem = stem_from_source(source_name);

    std::string id;
    std::string name;
    std::string description;
    std::string mode_str;
    PaletteInputs pal{};
    std::vector<std::string> warnings;

    // Extract custom properties (--var: value;) inside :root { ... } or anywhere in the stylesheet.
    std::size_t pos = 0;
    while (pos < stripped.size()) {
        const std::size_t var_start = stripped.find("--", pos);
        if (var_start == std::string::npos) {
            break;
        }
        const std::size_t colon = stripped.find(':', var_start + 2u);
        if (colon == std::string::npos) {
            break;
        }
        std::size_t end = stripped.find_first_of(";}", colon + 1u);
        if (end == std::string::npos) {
            end = stripped.size();
        }

        const std::string raw_prop = to_lower_ascii(trim_ascii(
            std::string_view(stripped).substr(var_start, colon - var_start)));
        const std::string raw_val = strip_css_important(
            std::string_view(stripped).substr(colon + 1u, end - (colon + 1u)));

        pos = (end < stripped.size()) ? (end + 1u) : stripped.size();

        // Normalize prefix: accept --betteram-*, --betteram-*, --spice-*, or --*
        std::string prop = raw_prop;
        if (prop.rfind("--betteram-", 0u) == 0u) {
            prop = prop.substr(11u);
        } else if (prop.rfind("--betteram-", 0u) == 0u) {
            prop = prop.substr(10u);
        } else if (prop.rfind("--spice-", 0u) == 0u) {
            prop = prop.substr(8u);
        } else if (prop.rfind("--", 0u) == 0u) {
            prop = prop.substr(2u);
        }
        std::replace(prop.begin(), prop.end(), '_', '-');

        if (prop == "id" || prop == "theme-id") {
            id = strip_quotes(raw_val);
            continue;
        }
        if (prop == "name" || prop == "theme-name") {
            name = strip_quotes(raw_val);
            continue;
        }
        if (prop == "description" || prop == "desc") {
            description = strip_quotes(raw_val);
            continue;
        }
        if (prop == "mode" || prop == "scheme" || prop == "color-scheme") {
            mode_str = strip_quotes(raw_val);
            continue;
        }

        auto assign_color = [&](std::optional<Rgba8>& slot) {
            const auto parsed = parse_flexible_color(raw_val);
            if (parsed.has_value()) {
                slot = parsed;
            } else {
                warnings.push_back("CSS variable '" + raw_prop + "' has invalid color value: " + raw_val);
            }
        };

        if (prop == "canvas" || prop == "bg" || prop == "background" || prop == "main") {
            assign_color(pal.canvas);
        } else if (prop == "surface" || prop == "sidebar" || prop == "panel" || prop == "player") {
            assign_color(pal.surface);
        } else if (prop == "elevated" || prop == "card") {
            assign_color(pal.elevated);
        } else if (prop == "border" || prop == "hairline" || prop == "divider") {
            assign_color(pal.hairline);
        } else if (prop == "text" || prop == "ink" || prop == "ink-primary" || prop == "fg" || prop == "foreground") {
            assign_color(pal.text);
        } else if (prop == "subtext" || prop == "ink-secondary" || prop == "muted" || prop == "secondary-text") {
            assign_color(pal.subtext);
        } else if (prop == "accent" || prop == "primary" || prop == "button" || prop == "button-active") {
            assign_color(pal.accent);
        }
    }

    if (!pal.has_any_color()) {
        ImportedThemeResult err{};
        err.format = ThemeSourceFormat::CssVariables;
        err.warnings = std::move(warnings);
        err.errors.push_back("CSS file defines no valid --betteram-* color variables");
        return err;
    }

    const std::optional<ColorScheme> explicit_mode = parse_mode_string(mode_str);
    const ColorScheme detected = explicit_mode.value_or(
        pal.canvas.has_value() ? detect_scheme_from_canvas(*pal.canvas) : ColorScheme::Dark);

    const PaletteInputs dark_pal =
        (detected == ColorScheme::Dark) ? pal : synthesize_companion_palette(pal, ColorScheme::Dark);
    const PaletteInputs light_pal =
        (detected == ColorScheme::Light) ? pal : synthesize_companion_palette(pal, ColorScheme::Light);

    return finalize_imported_theme(
        id.empty() ? fallback_stem : id,
        name.empty() ? prettify_name(id.empty() ? fallback_stem : id) : name,
        description,
        "1.0.0",
        ThemeSourceFormat::CssVariables,
        detected,
        dark_pal,
        light_pal,
        std::move(warnings));
}

std::vector<ImportedThemeResult> load_theme_file(const std::filesystem::path& file_path) {
    std::string io_err;
    const std::string content = read_file_to_string(file_path, io_err);
    if (!io_err.empty()) {
        ImportedThemeResult err{};
        err.source_path = file_path;
        err.errors.push_back(std::move(io_err));
        return {std::move(err)};
    }

    const std::string ext = to_lower_ascii(file_path.extension().string());
    const std::string fname = file_path.filename().string();

    std::vector<ImportedThemeResult> out;
    if (ext == ".ini") {
        out = parse_spicetify_color_ini(content, fname);
    } else if (ext == ".json") {
        out.push_back(parse_custom_theme_json(content, fname));
    } else if (ext == ".css") {
        out.push_back(parse_custom_theme_css(content, fname));
    } else {
        // Content sniff fallback when extension is non-standard.
        const std::string trimmed = trim_ascii(strip_utf8_bom(content));
        if (!trimmed.empty() && trimmed.front() == '{') {
            out.push_back(parse_custom_theme_json(content, fname));
        } else if (trimmed.find("--betteram-") != std::string::npos || trimmed.find("--betteram-") != std::string::npos || trimmed.find(":root") != std::string::npos) {
            out.push_back(parse_custom_theme_css(content, fname));
        } else if (trimmed.find('[') != std::string::npos && trimmed.find('=') != std::string::npos) {
            out = parse_spicetify_color_ini(content, fname);
        } else {
            ImportedThemeResult err{};
            err.source_path = file_path;
            err.errors.push_back("Unsupported theme file format: " + fname + " (expected .ini, .json, or .css)");
            out.push_back(std::move(err));
        }
    }

    for (auto& item : out) {
        item.source_path = file_path;
    }
    return out;
}

std::vector<ImportedThemeResult> load_user_themes_from_dir(const std::filesystem::path& dir) {
    std::vector<ImportedThemeResult> all;
    std::error_code ec;
    if (dir.empty() || !std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) {
        return all;
    }

    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) {
            break;
        }
        std::error_code entry_ec;
        if (!entry.is_regular_file(entry_ec) || entry_ec) {
            continue;
        }
        const std::string ext = to_lower_ascii(entry.path().extension().string());
        if (ext == ".ini" || ext == ".json" || ext == ".css") {
            files.push_back(entry.path());
        }
    }
    std::sort(files.begin(), files.end());

    std::unordered_set<std::string> used_ids;
    for (const auto& file : files) {
        auto loaded = load_theme_file(file);
        for (auto& item : loaded) {
            if (item.ok()) {
                std::string candidate = item.spec.id;
                if (!used_ids.insert(candidate).second) {
                    std::size_t suffix = 2u;
                    while (!used_ids.insert(candidate + "-" + std::to_string(suffix)).second) {
                        ++suffix;
                    }
                    const std::string unique_id = candidate + "-" + std::to_string(suffix);
                    item.warnings.push_back(
                        "Duplicate theme id '" + item.spec.id + "' disambiguated to '" + unique_id + "'");
                    item.spec.id = unique_id;
                    item.meta.id = unique_id;
                    const CompileResult d = compile_theme(item.spec, ColorScheme::Dark, std::nullopt, 1u);
                    if (d.ok()) {
                        item.compiled_dark = d.snapshot;
                    }
                    const CompileResult l = compile_theme(item.spec, ColorScheme::Light, std::nullopt, 1u);
                    if (l.ok()) {
                        item.compiled_light = l.snapshot;
                    }
                }
            }
            all.push_back(std::move(item));
        }
    }
    return all;
}

ThemeFileImportOutcome import_theme_file(
    const std::filesystem::path& src_path,
    const std::filesystem::path& dest_dir) {
    ThemeFileImportOutcome out{};

    std::error_code ec;
    if (src_path.empty() || !std::filesystem::exists(src_path, ec) || !std::filesystem::is_regular_file(src_path, ec)) {
        out.error = "Source theme file does not exist: " + src_path.string();
        return out;
    }

    auto parsed = load_theme_file(src_path);
    bool any_valid = false;
    for (const auto& t : parsed) {
        if (t.ok()) {
            any_valid = true;
            break;
        }
    }
    if (!any_valid) {
        out.themes = std::move(parsed);
        out.error = (!out.themes.empty() && !out.themes.front().errors.empty())
                        ? out.themes.front().errors.front()
                        : "Theme file could not be imported";
        return out;
    }

    if (dest_dir.empty()) {
        out.error = "Destination themes directory must not be empty";
        return out;
    }
    std::filesystem::create_directories(dest_dir, ec);
    if (ec) {
        out.error = "Failed to create themes directory '" + dest_dir.string() + "': " + ec.message();
        return out;
    }

    std::string safe_name = sanitize_filename(src_path.filename().string());
    if (safe_name.empty()) {
        safe_name = "imported-theme.json";
    }
    const std::filesystem::path target_path = dest_dir / safe_name;

    std::error_code eq_ec;
    const bool same_file =
        std::filesystem::exists(target_path, eq_ec) &&
        std::filesystem::equivalent(src_path, target_path, eq_ec);

    if (!same_file) {
        std::filesystem::copy_file(
            src_path,
            target_path,
            std::filesystem::copy_options::overwrite_existing,
            ec);
        if (ec) {
            out.error = "Failed to copy theme file into '" + target_path.string() + "': " + ec.message();
            return out;
        }
    }

    for (auto& t : parsed) {
        t.source_path = target_path;
    }
    out.ok = true;
    out.installed_path = target_path;
    out.themes = std::move(parsed);
    return out;
}

StarterTemplateOutcome write_starter_template(const std::filesystem::path& dest_dir) {
    StarterTemplateOutcome out{};
    if (dest_dir.empty()) {
        out.error = "Destination themes directory must not be empty";
        return out;
    }

    std::error_code ec;
    std::filesystem::create_directories(dest_dir, ec);
    if (ec) {
        out.error = "Failed to create themes directory '" + dest_dir.string() + "': " + ec.message();
        return out;
    }

    constexpr const char* kStarterJson = R"({
  "id": "my-betteram-theme",
  "name": "My BetterAM Theme",
  "description": "Editable starter palette. Customize hex colors and BetterAM reloads automatically.",
  "version": "1.0.0",
  "mode": "dark",
  "canvas": "#0B0D14",
  "surface": "#131724",
  "elevated": "#1C2236",
  "border": "#2C3552",
  "text": "#F3F6FD",
  "subtext": "#A1AECB",
  "accent": "#FF4F79"
}
)";

    const std::filesystem::path target = dest_dir / "my-betteram-theme.json";
    {
        std::ofstream ofs(target, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            out.error = "Unable to write starter template to: " + target.string();
            return out;
        }
        ofs << kStarterJson;
        if (!ofs.good()) {
            out.error = "Failed while writing starter template to: " + target.string();
            return out;
        }
    }

    out.preview = parse_custom_theme_json(kStarterJson, target.filename().string());
    out.preview.source_path = target;
    if (!out.preview.ok()) {
        out.error = out.preview.errors.empty() ? "Starter template failed validation" : out.preview.errors.front();
        return out;
    }

    out.ok = true;
    out.created_path = target;
    return out;
}

StarterTemplateOutcome save_custom_theme_json(
    const std::filesystem::path& dest_dir,
    std::string_view name,
    std::string_view description,
    ColorScheme mode,
    Rgba8 canvas,
    Rgba8 surface,
    Rgba8 elevated,
    Rgba8 accent) {
    StarterTemplateOutcome out{};
    if (dest_dir.empty()) {
        out.error = "Destination themes directory must not be empty";
        return out;
    }

    std::error_code ec;
    std::filesystem::create_directories(dest_dir, ec);
    if (ec) {
        out.error = "Failed to create themes directory: " + ec.message();
        return out;
    }

    std::string clean_name(name);
    if (clean_name.empty()) clean_name = "Custom Studio Theme";
    std::string slug;
    for (unsigned char ch : clean_name) {
        if (std::isalnum(ch)) {
            slug.push_back(static_cast<char>(std::tolower(ch)));
        } else if (!slug.empty() && slug.back() != '-') {
            slug.push_back('-');
        }
    }
    while (!slug.empty() && slug.back() == '-') slug.pop_back();
    if (slug.empty()) slug = "custom-studio-theme";

    auto hex_of = [](Rgba8 c) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "#%02X%02X%02X", c.r, c.g, c.b);
        return std::string(buf);
    };
    const bool is_light = (mode == ColorScheme::Light);
    const Rgba8 text_c = is_light ? Rgba8{24, 27, 34, 255} : Rgba8{242, 245, 251, 255};
    const Rgba8 sub_c = is_light ? Rgba8{94, 102, 118, 255} : Rgba8{158, 168, 186, 255};
    const Rgba8 border_c = is_light
        ? Rgba8{static_cast<std::uint8_t>(std::max(0, static_cast<int>(surface.r) - 24)),
                static_cast<std::uint8_t>(std::max(0, static_cast<int>(surface.g) - 24)),
                static_cast<std::uint8_t>(std::max(0, static_cast<int>(surface.b) - 24)), 255}
        : Rgba8{static_cast<std::uint8_t>(std::min(255, static_cast<int>(elevated.r) + 18)),
                static_cast<std::uint8_t>(std::min(255, static_cast<int>(elevated.g) + 18)),
                static_cast<std::uint8_t>(std::min(255, static_cast<int>(elevated.b) + 18)), 255};

    nlohmann::json j;
    j["id"] = slug;
    j["name"] = clean_name;
    j["description"] = description.empty()
        ? "Created in BetterAM Theme Studio with automatic WCAG AA contrast protection."
        : std::string(description);
    j["version"] = "1.0.0";
    j["mode"] = is_light ? "light" : "dark";
    j["canvas"] = hex_of(canvas);
    j["surface"] = hex_of(surface);
    j["elevated"] = hex_of(elevated);
    j["border"] = hex_of(border_c);
    j["text"] = hex_of(text_c);
    j["subtext"] = hex_of(sub_c);
    j["accent"] = hex_of(accent);

    const std::string json_str = j.dump(2) + "\n";
    const std::filesystem::path target = dest_dir / (slug + ".json");
    {
        std::ofstream ofs(target, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            out.error = "Unable to write theme to: " + target.string();
            return out;
        }
        ofs << json_str;
        if (!ofs.good()) {
            out.error = "Failed writing theme file: " + target.string();
            return out;
        }
    }

    out.preview = parse_custom_theme_json(json_str, target.filename().string());
    out.preview.source_path = target;
    if (!out.preview.ok()) {
        out.error = out.preview.errors.empty() ? "Saved theme failed validation" : out.preview.errors.front();
        return out;
    }
    out.ok = true;
    out.created_path = target;
    return out;
}

} // namespace betteram::core
