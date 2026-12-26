#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace betteram::core {

enum class ColorScheme : std::uint8_t {
    Dark = 0,
    Light = 1,
};

struct Rgba8 {
    std::uint8_t r{0};
    std::uint8_t g{0};
    std::uint8_t b{0};
    std::uint8_t a{255};

    constexpr bool operator==(const Rgba8&) const noexcept = default;
};

struct LinearRgb {
    double r{0.0};
    double g{0.0};
    double b{0.0};
};

struct Oklab {
    double l{0.0};
    double a{0.0};
    double b{0.0};
};

struct Oklch {
    double l{0.0}; // Perceptual lightness [0, 1]
    double c{0.0}; // Chroma >= 0
    double h{0.0}; // Hue in degrees [0, 360)
    double alpha{1.0};
};

struct ArtworkPalette {
    Oklch canvas{};
    Oklch surface{};
    Oklch elevated{};
    Oklch accent{};
    Oklch accent_muted{};
    Oklch glow_tint{};
};

// Exact IEC 61966-2-1 sRGB <-> Linear RGB conversions
[[nodiscard]] double srgb_channel_to_linear(double c) noexcept;
[[nodiscard]] double linear_channel_to_srgb(double c) noexcept;
[[nodiscard]] LinearRgb rgba8_to_linear(Rgba8 color) noexcept;
[[nodiscard]] Rgba8 linear_to_rgba8(LinearRgb color, double alpha = 1.0) noexcept;

// Exact Bjorn Ottosson OKLab <-> Linear sRGB <-> OKLCH conversions
[[nodiscard]] Oklab linear_to_oklab(LinearRgb rgb) noexcept;
[[nodiscard]] LinearRgb oklab_to_linear(Oklab lab) noexcept;
[[nodiscard]] Oklch oklab_to_oklch(Oklab lab, double alpha = 1.0) noexcept;
[[nodiscard]] Oklab oklch_to_oklab(Oklch lch) noexcept;

[[nodiscard]] Oklch rgba8_to_oklch(Rgba8 color) noexcept;

// True if linear RGB lies inside [0, 1]^3 sRGB gamut within epsilon
[[nodiscard]] bool in_srgb_gamut(LinearRgb rgb, double eps = 1e-6) noexcept;

// Perceptual gamut mapping: holds L and H constant while binary-searching chroma into sRGB
[[nodiscard]] Rgba8 oklch_to_rgba8(Oklch lch) noexcept;

// Perceptual OKLCH interpolation (shortest arc hue)
[[nodiscard]] Oklch mix_oklch(Oklch a, Oklch b, double t) noexcept;

// Exact WCAG 2.1 relative luminance and contrast ratio [1.0, 21.0]
[[nodiscard]] double relative_luminance(Rgba8 color) noexcept;
[[nodiscard]] double contrast_ratio(Rgba8 fg, Rgba8 bg) noexcept;
[[nodiscard]] double contrast_ratio(Oklch fg, Oklch bg) noexcept;

// Contrast-enforced perceptual solver: adjusts L (and C only if needed at boundary)
// so that oklch_to_rgba8(result) over oklch_to_rgba8(bg) achieves >= min_ratio.
// For min_ratio <= 4.5, mathematically guaranteed to succeed for every sRGB background.
[[nodiscard]] Oklch ensure_contrast(Oklch fg, Oklch bg, double min_ratio = 4.5) noexcept;

// Hex helpers (#RRGGBB or #RRGGBBAA)
[[nodiscard]] std::optional<Rgba8> parse_hex_rgba(std::string_view hex) noexcept;
[[nodiscard]] std::string format_hex_rgb(Rgba8 color);
[[nodiscard]] std::string format_hex_argb(Rgba8 color); // WinUI XAML #AARRGGBB format

// Deterministic weighted K-means++ 6-role artwork palette extractor in OKLab
[[nodiscard]] ArtworkPalette extract_artwork_palette(
    std::span<const Rgba8> pixels,
    ColorScheme scheme = ColorScheme::Dark);

} // namespace betteram::core
