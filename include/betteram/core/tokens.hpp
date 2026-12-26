#pragma once

#include "betteram/core/oklch.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

namespace betteram::core {

enum class ArtworkRole : std::uint8_t {
    Canvas,
    Surface,
    Elevated,
    Accent,
    AccentMuted,
    GlowTint,
};

struct TokenLiteral {
    Oklch color{};
};

struct TokenArtworkRef {
    ArtworkRole role{ArtworkRole::Canvas};
};

struct TokenAlias {
    std::string target;
};

struct TokenMix {
    std::string a;
    std::string b;
    double weight{0.5};
};

struct TokenContrastGuard {
    std::string foreground;
    std::string background;
    double min_ratio{4.5};
};

using TokenExpr = std::variant<
    TokenLiteral,
    TokenArtworkRef,
    TokenAlias,
    TokenMix,
    TokenContrastGuard>;

struct LivelinessDials {
    std::uint8_t energy{2}; // 1..3
    std::uint8_t rhythm{2}; // 1..3
    std::uint8_t motion{1}; // 1..3
};

struct ContrastCheckPair {
    std::string foreground_token;
    std::string background_token;
    double min_ratio{4.5};
};

struct ThemeSpec {
    std::string id;
    std::string name;
    std::string version{"1.0.0"};
    LivelinessDials dials{};
    std::uint8_t glass_surfaces{0}; // Anti-Slop dose cap: <= 2
    std::uint8_t glow_accents{0};   // Anti-Slop dose cap: <= 2
    std::unordered_map<std::string, TokenExpr> dark_tokens;
    std::unordered_map<std::string, TokenExpr> light_tokens;
    std::vector<ContrastCheckPair> contrast_checks;
};

struct ResolvedToken {
    Oklch oklch{};
    Rgba8 rgba{};
};

struct ContrastAuditEntry {
    std::string foreground_token;
    std::string background_token;
    double required_ratio{4.5};
    double actual_ratio{1.0};
    bool passed{false};
};

// Immutable snapshot safely shareable across UI threads (MainWindow, FullScreen, MiniPlayer).
struct CompiledThemeSnapshot {
    std::string theme_id;
    std::string theme_version;
    ColorScheme scheme{ColorScheme::Dark};
    std::uint64_t revision{0};
    std::unordered_map<std::string, ResolvedToken> tokens;
    std::vector<ContrastAuditEntry> audit;

    [[nodiscard]] std::optional<ResolvedToken> find(std::string_view key) const;
    [[nodiscard]] bool all_contrast_checks_passed() const noexcept;
};

struct CompileResult {
    std::shared_ptr<const CompiledThemeSnapshot> snapshot;
    std::vector<std::string> errors;

    [[nodiscard]] bool ok() const noexcept { return errors.empty() && snapshot != nullptr; }
};

[[nodiscard]] CompileResult compile_theme(
    const ThemeSpec& spec,
    ColorScheme scheme,
    const std::optional<ArtworkPalette>& artwork = std::nullopt,
    std::uint64_t revision = 1);

// Flagship starter specification (Atelier: Swiss archival print & vinyl liner notes).
[[nodiscard]] ThemeSpec make_atelier_theme_spec();

} // namespace betteram::core
