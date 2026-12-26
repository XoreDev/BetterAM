#include "betteram/core/lyrics_engine.hpp"

#include <algorithm>
#include <cmath>

namespace betteram::core {

namespace {

// Minimal safe UTF-8 decoder for script detection.
std::uint32_t next_codepoint(std::string_view s, std::size_t& idx) noexcept {
    const unsigned char b0 = static_cast<unsigned char>(s[idx++]);
    if (b0 < 0x80u) return b0;
    if ((b0 & 0xE0u) == 0xC0u && idx < s.size()) {
        const std::uint32_t b1 = static_cast<unsigned char>(s[idx++]) & 0x3Fu;
        return ((b0 & 0x1Fu) << 6) | b1;
    }
    if ((b0 & 0xF0u) == 0xE0u && idx + 1 < s.size()) {
        const std::uint32_t b1 = static_cast<unsigned char>(s[idx++]) & 0x3Fu;
        const std::uint32_t b2 = static_cast<unsigned char>(s[idx++]) & 0x3Fu;
        return ((b0 & 0x0Fu) << 12) | (b1 << 6) | b2;
    }
    if ((b0 & 0xF8u) == 0xF0u && idx + 2 < s.size()) {
        const std::uint32_t b1 = static_cast<unsigned char>(s[idx++]) & 0x3Fu;
        const std::uint32_t b2 = static_cast<unsigned char>(s[idx++]) & 0x3Fu;
        const std::uint32_t b3 = static_cast<unsigned char>(s[idx++]) & 0x3Fu;
        return ((b0 & 0x07u) << 18) | (b1 << 12) | (b2 << 6) | b3;
    }
    return 0xFFFDu;
}

bool is_cjk(std::uint32_t cp) noexcept {
    return (cp >= 0x3040u && cp <= 0x30FFu) || // Hiragana & Katakana
           (cp >= 0x4E00u && cp <= 0x9FFFu) || // CJK Unified Ideographs
           (cp >= 0x3400u && cp <= 0x4DBFu) || // CJK Extension A
           (cp >= 0xAC00u && cp <= 0xD7AFu);   // Hangul Syllables
}

bool is_rtl(std::uint32_t cp) noexcept {
    return (cp >= 0x0590u && cp <= 0x05FFu) || // Hebrew
           (cp >= 0x0600u && cp <= 0x06FFu) || // Arabic
           (cp >= 0x0750u && cp <= 0x077Fu);   // Arabic Supplement
}

} // namespace

ScriptBehavior detect_script_behavior(std::string_view utf8_text) noexcept {
    std::size_t idx = 0;
    std::size_t cjk_count = 0;
    std::size_t rtl_count = 0;
    while (idx < utf8_text.size()) {
        const std::uint32_t cp = next_codepoint(utf8_text, idx);
        if (is_cjk(cp)) ++cjk_count;
        else if (is_rtl(cp)) ++rtl_count;
    }
    if (rtl_count > 0 && rtl_count >= cjk_count) return ScriptBehavior::Rtl;
    if (cjk_count > 0) return ScriptBehavior::CjkNoWordBloom;
    return ScriptBehavior::LatinLtr;
}

void KineticLyricsEngine::load_lines(std::vector<LyricLine> lines) {
    lines_ = std::move(lines);
    spring_pos_ = 0.0;
    spring_vel_ = 0.0;
    last_active_line_ = 0;
}

std::vector<RenderedLyricLine> KineticLyricsEngine::evaluate(double playback_sec, double dt_sec) {
    std::vector<RenderedLyricLine> out;
    if (lines_.empty()) return out;

    // Locate active line via binary/linear scan.
    std::size_t active = 0;
    for (std::size_t i = 0; i < lines_.size(); ++i) {
        if (playback_sec >= lines_[i].start_sec) {
            active = i;
        } else {
            break;
        }
    }

    const auto& cur = lines_[active];
    const double span = std::max(0.05, cur.end_sec - cur.start_sec);
    const double target_progress = std::clamp((playback_sec - cur.start_sec) / span, 0.0, 1.0);

    if (active != last_active_line_ || config_.reduced_motion || dt_sec <= 0.0) {
        spring_pos_ = target_progress;
        spring_vel_ = 0.0;
        last_active_line_ = active;
    } else {
        // Critically damped spring (omega = 16 rad/s, zeta = 1.0)
        constexpr double kOmega = 16.0;
        const double clamped_dt = std::clamp(dt_sec, 0.0, 0.05);
        const double accel = kOmega * kOmega * (target_progress - spring_pos_) - 2.0 * kOmega * spring_vel_;
        spring_vel_ += accel * clamped_dt;
        spring_pos_ = std::clamp(spring_pos_ + spring_vel_ * clamped_dt, 0.0, 1.0);
    }

    const int half_window = std::max(1, static_cast<int>(config_.focal_window_lines) / 2);
    out.reserve(lines_.size());

    for (std::size_t i = 0; i < lines_.size(); ++i) {
        const int dist = static_cast<int>(i) - static_cast<int>(active);
        const int abs_dist = std::abs(dist);
        if (abs_dist > half_window) continue;

        const ScriptBehavior script = detect_script_behavior(lines_[i].text);
        const bool bloom = (script != ScriptBehavior::CjkNoWordBloom) || config_.allow_cjk_word_bloom;

        const double norm_dist = static_cast<double>(abs_dist) / static_cast<double>(half_window);
        const double opacity = (abs_dist == 0) ? 1.0 : std::clamp(1.0 - 0.58 * norm_dist, 0.28, 0.85);
        const double blur_px = (abs_dist == 0) ? 0.0 : config_.inactive_blur_max_px * norm_dist;
        const double scale = (abs_dist == 0) ? (config_.reduced_motion ? 1.0 : 1.04) : 1.0;

        out.push_back(RenderedLyricLine{
            .line_index = i,
            .is_active = (abs_dist == 0),
            .distance_from_active = dist,
            .opacity = opacity,
            .blur_px = blur_px,
            .scale = scale,
            .active_word_progress = (abs_dist == 0) ? spring_pos_ : (dist < 0 ? 1.0 : 0.0),
            .word_bloom_enabled = bloom,
            .script = script,
        });
    }

    return out;
}

std::optional<double> KineticLyricsEngine::seek_target_for_line(std::size_t line_index) const noexcept {
    if (line_index >= lines_.size()) return std::nullopt;
    return lines_[line_index].start_sec;
}

} // namespace betteram::core
