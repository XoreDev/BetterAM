#include "betteram/core/oklch.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <limits>
#include <numbers>
#include <vector>

namespace betteram::core {

namespace {

constexpr double kPi = std::numbers::pi_v<double>;
constexpr double kDegToRad = kPi / 180.0;
constexpr double kRadToDeg = 180.0 / kPi;

[[nodiscard]] double clamp01(double v) noexcept {
    if (std::isnan(v)) return 0.0;
    return std::clamp(v, 0.0, 1.0);
}

[[nodiscard]] double normalize_hue(double h) noexcept {
    if (!std::isfinite(h)) return 0.0;
    double r = std::fmod(h, 360.0);
    if (r < 0.0) r += 360.0;
    if (r >= 360.0) r = 0.0;
    return r;
}

[[nodiscard]] std::uint8_t float_to_u8(double v) noexcept {
    const double clamped = clamp01(v);
    return static_cast<std::uint8_t>(std::lround(clamped * 255.0));
}

[[nodiscard]] std::optional<std::uint8_t> parse_hex_byte(char hi, char lo) noexcept {
    auto nibble = [](char ch) -> int {
        if (ch >= '0' && ch <= '9') return ch - '0';
        if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
        if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
        return -1;
    };
    const int h = nibble(hi);
    const int l = nibble(lo);
    if (h < 0 || l < 0) return std::nullopt;
    return static_cast<std::uint8_t>((h << 4) | l);
}

[[nodiscard]] Oklch search_contrast_direction(
    Oklch fg,
    Rgba8 bg_rgba,
    double target_l,
    double min_ratio) noexcept {
    const Oklch base{clamp01(fg.l), std::max(0.0, fg.c), normalize_hue(fg.h), clamp01(fg.alpha)};

    // First try holding chroma constant while moving lightness toward target_l (0.0 or 1.0).
    const Oklch extreme{target_l, base.c, base.h, base.alpha};
    if (contrast_ratio(oklch_to_rgba8(extreme), bg_rgba) >= min_ratio) {
        double lo = base.l;
        double hi = target_l;
        Oklch best = extreme;
        for (int i = 0; i < 32; ++i) {
            const double mid = 0.5 * (lo + hi);
            const Oklch cand{mid, base.c, base.h, base.alpha};
            if (contrast_ratio(oklch_to_rgba8(cand), bg_rgba) >= min_ratio) {
                best = cand;
                hi = mid;
            } else {
                lo = mid;
            }
        }
        return best;
    }

    // If holding chroma hits gamut ceiling before reaching target contrast, reduce chroma at target_l.
    double lo_c = 0.0;
    double hi_c = base.c;
    Oklch best{target_l, 0.0, base.h, base.alpha};
    if (contrast_ratio(oklch_to_rgba8(best), bg_rgba) < min_ratio) {
        return best;
    }
    for (int i = 0; i < 24; ++i) {
        const double mid_c = 0.5 * (lo_c + hi_c);
        const Oklch cand{target_l, mid_c, base.h, base.alpha};
        if (contrast_ratio(oklch_to_rgba8(cand), bg_rgba) >= min_ratio) {
            best = cand;
            lo_c = mid_c;
        } else {
            hi_c = mid_c;
        }
    }
    return best;
}

} // namespace

double srgb_channel_to_linear(double c) noexcept {
    const double v = clamp01(c);
    if (v <= 0.04045) {
        return v / 12.92;
    }
    return std::pow((v + 0.055) / 1.055, 2.4);
}

double linear_channel_to_srgb(double c) noexcept {
    const double v = clamp01(c);
    if (v <= 0.0031308) {
        return 12.92 * v;
    }
    return 1.055 * std::pow(v, 1.0 / 2.4) - 0.055;
}

LinearRgb rgba8_to_linear(Rgba8 color) noexcept {
    return LinearRgb{
        srgb_channel_to_linear(static_cast<double>(color.r) / 255.0),
        srgb_channel_to_linear(static_cast<double>(color.g) / 255.0),
        srgb_channel_to_linear(static_cast<double>(color.b) / 255.0),
    };
}

Rgba8 linear_to_rgba8(LinearRgb color, double alpha) noexcept {
    return Rgba8{
        float_to_u8(linear_channel_to_srgb(color.r)),
        float_to_u8(linear_channel_to_srgb(color.g)),
        float_to_u8(linear_channel_to_srgb(color.b)),
        float_to_u8(alpha),
    };
}

Oklab linear_to_oklab(LinearRgb rgb) noexcept {
    const double l = 0.4122214708 * rgb.r + 0.5363325363 * rgb.g + 0.0514459929 * rgb.b;
    const double m = 0.2119034982 * rgb.r + 0.6806995451 * rgb.g + 0.1073969566 * rgb.b;
    const double s = 0.0883024619 * rgb.r + 0.2817188376 * rgb.g + 0.6299787005 * rgb.b;

    const double l_ = std::cbrt(l);
    const double m_ = std::cbrt(m);
    const double s_ = std::cbrt(s);

    return Oklab{
        0.2104542553 * l_ + 0.7936177850 * m_ - 0.0040720468 * s_,
        1.9779984951 * l_ - 2.4285922050 * m_ + 0.4505937099 * s_,
        0.0259040371 * l_ + 0.7827717662 * m_ - 0.8086757660 * s_,
    };
}

LinearRgb oklab_to_linear(Oklab lab) noexcept {
    const double l_ = lab.l + 0.3963377774 * lab.a + 0.2158037573 * lab.b;
    const double m_ = lab.l - 0.1055613458 * lab.a - 0.0638541728 * lab.b;
    const double s_ = lab.l - 0.0894841775 * lab.a - 1.2914855480 * lab.b;

    const double l = l_ * l_ * l_;
    const double m = m_ * m_ * m_;
    const double s = s_ * s_ * s_;

    return LinearRgb{
        +4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s,
        -1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s,
        -0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s,
    };
}

Oklch oklab_to_oklch(Oklab lab, double alpha) noexcept {
    const double c = std::hypot(lab.a, lab.b);
    const double h = (c < 1e-7) ? 0.0 : normalize_hue(std::atan2(lab.b, lab.a) * kRadToDeg);
    return Oklch{lab.l, c, h, clamp01(alpha)};
}

Oklab oklch_to_oklab(Oklch lch) noexcept {
    const double rad = normalize_hue(lch.h) * kDegToRad;
    const double c = std::max(0.0, lch.c);
    return Oklab{lch.l, c * std::cos(rad), c * std::sin(rad)};
}

Oklch rgba8_to_oklch(Rgba8 color) noexcept {
    const Oklab lab = linear_to_oklab(rgba8_to_linear(color));
    return oklab_to_oklch(lab, static_cast<double>(color.a) / 255.0);
}

bool in_srgb_gamut(LinearRgb rgb, double eps) noexcept {
    return rgb.r >= -eps && rgb.r <= 1.0 + eps &&
           rgb.g >= -eps && rgb.g <= 1.0 + eps &&
           rgb.b >= -eps && rgb.b <= 1.0 + eps;
}

Rgba8 oklch_to_rgba8(Oklch lch) noexcept {
    const double l = clamp01(lch.l);
    const double h = normalize_hue(lch.h);
    const double alpha = clamp01(lch.alpha);

    if (l <= 1e-7) {
        return Rgba8{0, 0, 0, float_to_u8(alpha)};
    }
    if (l >= 1.0 - 1e-7) {
        return Rgba8{255, 255, 255, float_to_u8(alpha)};
    }

    const double c_in = std::max(0.0, lch.c);
    LinearRgb rgb = oklab_to_linear(oklch_to_oklab(Oklch{l, c_in, h, alpha}));
    if (in_srgb_gamut(rgb)) {
        return linear_to_rgba8(rgb, alpha);
    }

    // Binary search chroma down while holding lightness and hue constant.
    double lo = 0.0;
    double hi = c_in;
    LinearRgb best = oklab_to_linear(Oklab{l, 0.0, 0.0});
    for (int i = 0; i < 24; ++i) {
        const double mid = 0.5 * (lo + hi);
        const LinearRgb cand = oklab_to_linear(oklch_to_oklab(Oklch{l, mid, h, alpha}));
        if (in_srgb_gamut(cand)) {
            best = cand;
            lo = mid;
        } else {
            hi = mid;
        }
    }
    return linear_to_rgba8(best, alpha);
}

Oklch mix_oklch(Oklch a, Oklch b, double t) noexcept {
    const double u = clamp01(t);
    const double l = a.l + (b.l - a.l) * u;
    const double c = a.c + (b.c - a.c) * u;
    const double alpha = a.alpha + (b.alpha - a.alpha) * u;

    // Achromatic fallback avoids spurious hue spins when either endpoint has near-zero chroma.
    double h = 0.0;
    if (a.c < 1e-5 && b.c < 1e-5) {
        h = 0.0;
    } else if (a.c < 1e-5) {
        h = normalize_hue(b.h);
    } else if (b.c < 1e-5) {
        h = normalize_hue(a.h);
    } else {
        double dh = normalize_hue(b.h) - normalize_hue(a.h);
        if (dh > 180.0) dh -= 360.0;
        if (dh < -180.0) dh += 360.0;
        h = normalize_hue(a.h + dh * u);
    }

    return Oklch{clamp01(l), std::max(0.0, c), h, clamp01(alpha)};
}

double relative_luminance(Rgba8 color) noexcept {
    const LinearRgb lin = rgba8_to_linear(color);
    return 0.2126 * lin.r + 0.7152 * lin.g + 0.0722 * lin.b;
}

double contrast_ratio(Rgba8 fg, Rgba8 bg) noexcept {
    const double l1 = relative_luminance(fg);
    const double l2 = relative_luminance(bg);
    const double lighter = std::max(l1, l2);
    const double darker = std::min(l1, l2);
    return (lighter + 0.05) / (darker + 0.05);
}

double contrast_ratio(Oklch fg, Oklch bg) noexcept {
    return contrast_ratio(oklch_to_rgba8(fg), oklch_to_rgba8(bg));
}

Oklch ensure_contrast(Oklch fg, Oklch bg, double min_ratio) noexcept {
    const Rgba8 bg_rgba = oklch_to_rgba8(bg);
    const Rgba8 fg_rgba = oklch_to_rgba8(fg);
    if (contrast_ratio(fg_rgba, bg_rgba) >= min_ratio) {
        return fg;
    }

    const double contrast_with_white = contrast_ratio(Rgba8{255, 255, 255, 255}, bg_rgba);
    const double contrast_with_black = contrast_ratio(Rgba8{0, 0, 0, 255}, bg_rgba);

    // Prefer the polarity with higher maximum headroom; fall back to opposite if needed.
    const double primary_target = (contrast_with_white >= contrast_with_black) ? 1.0 : 0.0;
    const double secondary_target = 1.0 - primary_target;

    // If user's foreground is already closer to secondary_target AND secondary_target can satisfy min_ratio,
    // check if preserving user's polarity works first for minimal visual disruption.
    const bool fg_prefers_secondary = (secondary_target == 1.0) ? (fg.l > bg.l) : (fg.l < bg.l);
    if (fg_prefers_secondary) {
        const double sec_max = (secondary_target == 1.0) ? contrast_with_white : contrast_with_black;
        if (sec_max >= min_ratio) {
            const Oklch sec = search_contrast_direction(fg, bg_rgba, secondary_target, min_ratio);
            if (contrast_ratio(oklch_to_rgba8(sec), bg_rgba) >= min_ratio) {
                return sec;
            }
        }
    }

    const Oklch primary = search_contrast_direction(fg, bg_rgba, primary_target, min_ratio);
    if (contrast_ratio(oklch_to_rgba8(primary), bg_rgba) >= min_ratio) {
        return primary;
    }

    // Hard guarantee fallback: pure white or black (whichever maximizes contrast).
    return Oklch{primary_target, 0.0, normalize_hue(fg.h), clamp01(fg.alpha)};
}

std::optional<Rgba8> parse_hex_rgba(std::string_view hex) noexcept {
    if (hex.empty()) return std::nullopt;
    if (hex.front() == '#') hex.remove_prefix(1);
    if (hex.size() != 6 && hex.size() != 8) return std::nullopt;

    const auto r = parse_hex_byte(hex[0], hex[1]);
    const auto g = parse_hex_byte(hex[2], hex[3]);
    const auto b = parse_hex_byte(hex[4], hex[5]);
    if (!r || !g || !b) return std::nullopt;

    std::uint8_t a = 255;
    if (hex.size() == 8) {
        const auto parsed_a = parse_hex_byte(hex[6], hex[7]);
        if (!parsed_a) return std::nullopt;
        a = *parsed_a;
    }
    return Rgba8{*r, *g, *b, a};
}

std::string format_hex_rgb(Rgba8 color) {
    char buf[8]{};
    std::snprintf(buf, sizeof(buf), "#%02X%02X%02X", color.r, color.g, color.b);
    return std::string(buf);
}

std::string format_hex_argb(Rgba8 color) {
    char buf[10]{};
    std::snprintf(buf, sizeof(buf), "#%02X%02X%02X%02X", color.a, color.r, color.g, color.b);
    return std::string(buf);
}

ArtworkPalette extract_artwork_palette(std::span<const Rgba8> pixels, ColorScheme scheme) {
    // Filter opaque pixels and downsample deterministically to at most 1024 samples.
    std::vector<Oklab> samples;
    samples.reserve(std::min<std::size_t>(pixels.size(), 1024));

    const std::size_t stride = std::max<std::size_t>(1, pixels.size() / 1024);
    for (std::size_t i = 0; i < pixels.size(); i += stride) {
        const Rgba8 px = pixels[i];
        if (px.a < 128) continue;
        samples.push_back(linear_to_oklab(rgba8_to_linear(px)));
    }

    auto neutral_fallback = [scheme]() -> ArtworkPalette {
        if (scheme == ColorScheme::Light) {
            return ArtworkPalette{
                .canvas = Oklch{0.96, 0.008, 250.0, 1.0},
                .surface = Oklch{0.985, 0.005, 250.0, 1.0},
                .elevated = Oklch{1.0, 0.003, 250.0, 1.0},
                .accent = Oklch{0.48, 0.14, 250.0, 1.0},
                .accent_muted = Oklch{0.62, 0.07, 250.0, 1.0},
                .glow_tint = Oklch{0.88, 0.03, 250.0, 0.35},
            };
        }
        return ArtworkPalette{
            .canvas = Oklch{0.15, 0.012, 250.0, 1.0},
            .surface = Oklch{0.20, 0.014, 250.0, 1.0},
            .elevated = Oklch{0.26, 0.016, 250.0, 1.0},
            .accent = Oklch{0.72, 0.14, 250.0, 1.0},
            .accent_muted = Oklch{0.56, 0.08, 250.0, 1.0},
            .glow_tint = Oklch{0.42, 0.09, 250.0, 0.35},
        };
    };

    if (samples.empty()) {
        return neutral_fallback();
    }

    auto dist_sq = [](Oklab x, Oklab y) noexcept {
        const double dl = x.l - y.l;
        const double da = x.a - y.a;
        const double db = x.b - y.b;
        return dl * dl + da * da + db * db;
    };

    // Deterministic K-means++ initialization (farthest-point seeding from median lightness pixel).
    constexpr std::size_t kClusters = 6;
    const std::size_t k = std::min<std::size_t>(kClusters, samples.size());
    std::vector<Oklab> centroids;
    centroids.reserve(k);

    // Seed 0: pick sample closest to average sample for deterministic stability.
    Oklab mean{0.0, 0.0, 0.0};
    for (const auto& s : samples) {
        mean.l += s.l;
        mean.a += s.a;
        mean.b += s.b;
    }
    const double inv_n = 1.0 / static_cast<double>(samples.size());
    mean.l *= inv_n;
    mean.a *= inv_n;
    mean.b *= inv_n;

    std::size_t first_idx = 0;
    double best_d = std::numeric_limits<double>::max();
    for (std::size_t i = 0; i < samples.size(); ++i) {
        const double d = dist_sq(samples[i], mean);
        if (d < best_d) {
            best_d = d;
            first_idx = i;
        }
    }
    centroids.push_back(samples[first_idx]);

    while (centroids.size() < k) {
        std::size_t farthest_idx = 0;
        double max_min_d = -1.0;
        for (std::size_t i = 0; i < samples.size(); ++i) {
            double min_d = std::numeric_limits<double>::max();
            for (const auto& c : centroids) {
                min_d = std::min(min_d, dist_sq(samples[i], c));
            }
            if (min_d > max_min_d) {
                max_min_d = min_d;
                farthest_idx = i;
            }
        }
        centroids.push_back(samples[farthest_idx]);
    }

    std::vector<std::size_t> counts(k, 0);
    for (int iter = 0; iter < 12; ++iter) {
        std::vector<Oklab> sums(k, Oklab{0.0, 0.0, 0.0});
        std::fill(counts.begin(), counts.end(), 0);

        for (const auto& s : samples) {
            std::size_t best_c = 0;
            double min_d = std::numeric_limits<double>::max();
            for (std::size_t c = 0; c < k; ++c) {
                const double d = dist_sq(s, centroids[c]);
                if (d < min_d) {
                    min_d = d;
                    best_c = c;
                }
            }
            sums[best_c].l += s.l;
            sums[best_c].a += s.a;
            sums[best_c].b += s.b;
            counts[best_c] += 1;
        }

        for (std::size_t c = 0; c < k; ++c) {
            if (counts[c] > 0) {
                const double inv = 1.0 / static_cast<double>(counts[c]);
                centroids[c] = Oklab{sums[c].l * inv, sums[c].a * inv, sums[c].b * inv};
            }
        }
    }

    // Score clusters for base hue (dominant) and accent hue (vibrant + meaningful coverage).
    std::size_t dominant_idx = 0;
    std::size_t accent_idx = 0;
    double best_accent_score = -1.0;

    for (std::size_t c = 0; c < k; ++c) {
        if (counts[c] > counts[dominant_idx]) {
            dominant_idx = c;
        }
        const Oklch lch = oklab_to_oklch(centroids[c]);
        const double coverage = static_cast<double>(counts[c]) * inv_n;
        const double mid_lightness_bonus = 1.0 - std::abs(lch.l - 0.58);
        const double score = (lch.c * 4.0) * std::sqrt(coverage) * std::max(0.2, mid_lightness_bonus);
        if (score > best_accent_score) {
            best_accent_score = score;
            accent_idx = c;
        }
    }

    const Oklch dom = oklab_to_oklch(centroids[dominant_idx]);
    const Oklch acc = oklab_to_oklch(centroids[accent_idx]);

    const double base_hue = dom.h;
    const double accent_hue = (acc.c > 0.025) ? acc.h : dom.h;
    const double base_chroma = std::clamp(dom.c * 0.28, 0.006, 0.032);
    const double accent_chroma = std::clamp(std::max(acc.c, 0.09), 0.08, 0.18);

    if (scheme == ColorScheme::Light) {
        return ArtworkPalette{
            .canvas = Oklch{0.96, base_chroma * 0.65, base_hue, 1.0},
            .surface = Oklch{0.985, base_chroma * 0.45, base_hue, 1.0},
            .elevated = Oklch{1.0, base_chroma * 0.25, base_hue, 1.0},
            .accent = Oklch{0.48, accent_chroma, accent_hue, 1.0},
            .accent_muted = Oklch{0.62, accent_chroma * 0.52, accent_hue, 1.0},
            .glow_tint = Oklch{0.84, accent_chroma * 0.45, accent_hue, 0.32},
        };
    }

    return ArtworkPalette{
        .canvas = Oklch{0.15, base_chroma, base_hue, 1.0},
        .surface = Oklch{0.20, base_chroma * 1.10, base_hue, 1.0},
        .elevated = Oklch{0.26, base_chroma * 1.15, base_hue, 1.0},
        .accent = Oklch{0.72, accent_chroma, accent_hue, 1.0},
        .accent_muted = Oklch{0.55, accent_chroma * 0.55, accent_hue, 1.0},
        .glow_tint = Oklch{0.42, accent_chroma * 0.72, accent_hue, 0.35},
    };
}

} // namespace betteram::core
