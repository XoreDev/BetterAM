#include "betteram/core/tokens.hpp"

#include <algorithm>
#include <unordered_set>

namespace betteram::core {

namespace {

enum class VisitState : std::uint8_t { Unvisited, Visiting, Visited };

Oklch resolve_artwork_role(const ArtworkPalette& pal, ArtworkRole role) noexcept {
    switch (role) {
        case ArtworkRole::Canvas: return pal.canvas;
        case ArtworkRole::Surface: return pal.surface;
        case ArtworkRole::Elevated: return pal.elevated;
        case ArtworkRole::Accent: return pal.accent;
        case ArtworkRole::AccentMuted: return pal.accent_muted;
        case ArtworkRole::GlowTint: return pal.glow_tint;
    }
    return pal.canvas;
}

ArtworkPalette default_palette(ColorScheme scheme) noexcept {
    return extract_artwork_palette({}, scheme);
}

bool evaluate_token(
    const std::string& name,
    const std::unordered_map<std::string, TokenExpr>& defs,
    const ArtworkPalette& artwork,
    std::unordered_map<std::string, VisitState>& states,
    std::unordered_map<std::string, Oklch>& resolved,
    std::vector<std::string>& errors) {
    const auto st_it = states.find(name);
    if (st_it != states.end()) {
        if (st_it->second == VisitState::Visited) {
            return resolved.contains(name);
        }
        if (st_it->second == VisitState::Visiting) {
            errors.push_back("Circular token reference detected at '" + name + "'");
            return false;
        }
    }

    const auto def_it = defs.find(name);
    if (def_it == defs.end()) {
        errors.push_back("Undefined token reference '" + name + "'");
        return false;
    }

    states[name] = VisitState::Visiting;

    const auto& expr = def_it->second;
    bool ok = true;
    Oklch result{};

    if (const auto* lit = std::get_if<TokenLiteral>(&expr)) {
        result = lit->color;
    } else if (const auto* art = std::get_if<TokenArtworkRef>(&expr)) {
        result = resolve_artwork_role(artwork, art->role);
    } else if (const auto* alias = std::get_if<TokenAlias>(&expr)) {
        if (evaluate_token(alias->target, defs, artwork, states, resolved, errors)) {
            result = resolved.at(alias->target);
        } else {
            ok = false;
        }
    } else if (const auto* mix = std::get_if<TokenMix>(&expr)) {
        const bool ok_a = evaluate_token(mix->a, defs, artwork, states, resolved, errors);
        const bool ok_b = evaluate_token(mix->b, defs, artwork, states, resolved, errors);
        if (ok_a && ok_b) {
            result = mix_oklch(resolved.at(mix->a), resolved.at(mix->b), mix->weight);
        } else {
            ok = false;
        }
    } else if (const auto* guard = std::get_if<TokenContrastGuard>(&expr)) {
        const bool ok_fg = evaluate_token(guard->foreground, defs, artwork, states, resolved, errors);
        const bool ok_bg = evaluate_token(guard->background, defs, artwork, states, resolved, errors);
        if (ok_fg && ok_bg) {
            result = ensure_contrast(resolved.at(guard->foreground), resolved.at(guard->background), guard->min_ratio);
        } else {
            ok = false;
        }
    }

    states[name] = VisitState::Visited;
    if (ok) {
        resolved[name] = result;
    }
    return ok;
}

} // namespace

std::optional<ResolvedToken> CompiledThemeSnapshot::find(std::string_view key) const {
    const auto it = tokens.find(std::string(key));
    if (it == tokens.end()) return std::nullopt;
    return it->second;
}

bool CompiledThemeSnapshot::all_contrast_checks_passed() const noexcept {
    for (const auto& entry : audit) {
        if (!entry.passed) return false;
    }
    return true;
}

CompileResult compile_theme(
    const ThemeSpec& spec,
    ColorScheme scheme,
    const std::optional<ArtworkPalette>& artwork,
    std::uint64_t revision) {
    CompileResult out{};

    if (spec.id.empty()) {
        out.errors.push_back("ThemeSpec.id must not be empty");
    }
    if (spec.dials.energy < 1 || spec.dials.energy > 3 ||
        spec.dials.rhythm < 1 || spec.dials.rhythm > 3 ||
        spec.dials.motion < 1 || spec.dials.motion > 3) {
        out.errors.push_back("Liveliness dials (energy/rhythm/motion) must each be in 1..3");
    }
    if (spec.glass_surfaces > 2) {
        out.errors.push_back("Anti-Slop dose cap violation: glass_surfaces exceeds maximum of 2");
    }
    if (spec.glow_accents > 2) {
        out.errors.push_back("Anti-Slop dose cap violation: glow_accents exceeds maximum of 2");
    }

    const auto& defs = (scheme == ColorScheme::Light && !spec.light_tokens.empty())
                           ? spec.light_tokens
                           : spec.dark_tokens;
    if (defs.empty()) {
        out.errors.push_back("ThemeSpec defines no tokens for selected color scheme");
    }

    if (!out.errors.empty()) {
        return out;
    }

    const ArtworkPalette effective_artwork = artwork.value_or(default_palette(scheme));

    // Deterministic evaluation order by sorted token names.
    std::vector<std::string> names;
    names.reserve(defs.size());
    for (const auto& [k, _] : defs) {
        names.push_back(k);
    }
    std::sort(names.begin(), names.end());

    std::unordered_map<std::string, VisitState> states;
    std::unordered_map<std::string, Oklch> resolved_oklch;
    for (const auto& name : names) {
        evaluate_token(name, defs, effective_artwork, states, resolved_oklch, out.errors);
    }

    if (!out.errors.empty()) {
        return out;
    }

    auto snap = std::make_shared<CompiledThemeSnapshot>();
    snap->theme_id = spec.id;
    snap->theme_version = spec.version;
    snap->scheme = scheme;
    snap->revision = revision;

    for (const auto& [name, lch] : resolved_oklch) {
        snap->tokens.emplace(name, ResolvedToken{lch, oklch_to_rgba8(lch)});
    }

    for (const auto& check : spec.contrast_checks) {
        const auto fg = snap->find(check.foreground_token);
        const auto bg = snap->find(check.background_token);
        if (!fg || !bg) {
            out.errors.push_back(
                "Contrast check references missing token: " +
                check.foreground_token + " / " + check.background_token);
            continue;
        }
        const double ratio = contrast_ratio(fg->rgba, bg->rgba);
        snap->audit.push_back(ContrastAuditEntry{
            .foreground_token = check.foreground_token,
            .background_token = check.background_token,
            .required_ratio = check.min_ratio,
            .actual_ratio = ratio,
            .passed = ratio >= check.min_ratio - 1e-9,
        });
    }

    if (out.errors.empty()) {
        out.snapshot = std::move(snap);
    }
    return out;
}

ThemeSpec make_atelier_theme_spec() {
    ThemeSpec spec{};
    spec.id = "atelier";
    spec.name = "Atelier";
    spec.version = "1.0.0";
    spec.dials = LivelinessDials{.energy = 2, .rhythm = 2, .motion = 1};
    spec.glass_surfaces = 0;
    spec.glow_accents = 0;

    // Light mode: warm archival cotton stock (#F6F3EC) + deep charcoal ink + deep forest accent.
    spec.light_tokens = {
        {"canvas", TokenLiteral{rgba8_to_oklch(*parse_hex_rgba("#F6F3EC"))}},
        {"surface", TokenLiteral{rgba8_to_oklch(*parse_hex_rgba("#FAF8F3"))}},
        {"elevated", TokenLiteral{rgba8_to_oklch(*parse_hex_rgba("#FFFFFF"))}},
        {"hairline", TokenLiteral{rgba8_to_oklch(*parse_hex_rgba("#DCD6C8"))}},
        {"ink.primary.raw", TokenLiteral{rgba8_to_oklch(*parse_hex_rgba("#171614"))}},
        {"ink.secondary.raw", TokenLiteral{rgba8_to_oklch(*parse_hex_rgba("#5A554C"))}},
        {"accent.raw", TokenLiteral{rgba8_to_oklch(*parse_hex_rgba("#1E563F"))}},
        {"ink.primary", TokenContrastGuard{"ink.primary.raw", "canvas", 7.0}},
        {"ink.secondary", TokenContrastGuard{"ink.secondary.raw", "canvas", 4.5}},
        {"ink.on_surface", TokenContrastGuard{"ink.primary.raw", "surface", 7.0}},
        {"ink.subtitle_on_surface", TokenContrastGuard{"ink.secondary.raw", "surface", 4.5}},
        {"accent.ink", TokenContrastGuard{"accent.raw", "surface", 4.5}},
    };

    // Dark mode (Vellum Ink): deep warm charcoal + bone ink + sage ink accent.
    spec.dark_tokens = {
        {"canvas", TokenLiteral{rgba8_to_oklch(*parse_hex_rgba("#141311"))}},
        {"surface", TokenLiteral{rgba8_to_oklch(*parse_hex_rgba("#1C1A17"))}},
        {"elevated", TokenLiteral{rgba8_to_oklch(*parse_hex_rgba("#24221E"))}},
        {"hairline", TokenLiteral{rgba8_to_oklch(*parse_hex_rgba("#322E29"))}},
        {"ink.primary.raw", TokenLiteral{rgba8_to_oklch(*parse_hex_rgba("#F2EFE9"))}},
        {"ink.secondary.raw", TokenLiteral{rgba8_to_oklch(*parse_hex_rgba("#B5AEA2"))}},
        {"accent.raw", TokenLiteral{rgba8_to_oklch(*parse_hex_rgba("#63B891"))}},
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

} // namespace betteram::core
