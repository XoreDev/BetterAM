#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace betteram::core {

enum class ScriptBehavior : std::uint8_t {
    LatinLtr = 0,
    CjkNoWordBloom = 1, // Disables per-character glow distortion on Han/Kana/Hangul by default
    Rtl = 2,            // Arabic / Hebrew right-to-left alignment
};

struct LyricWord {
    std::string text;
    double start_sec{0.0};
    double end_sec{0.0};
};

struct LyricLine {
    double start_sec{0.0};
    double end_sec{0.0};
    std::string text;
    std::optional<std::string> translation;
    std::vector<LyricWord> words;
};

struct LyricsStyleConfig {
    std::uint8_t focal_window_lines{5}; // 3, 5, or 7
    double inactive_blur_max_px{3.5};
    bool allow_cjk_word_bloom{false};
    bool reduced_motion{false};
};

struct RenderedLyricLine {
    std::size_t line_index{0};
    bool is_active{false};
    int distance_from_active{0};
    double opacity{1.0};
    double blur_px{0.0};
    double scale{1.0};
    double active_word_progress{0.0}; // [0, 1] spring-eased progression across active line
    bool word_bloom_enabled{true};
    ScriptBehavior script{ScriptBehavior::LatinLtr};
};

// Detect dominant script behavior from UTF-8 text (CJK bloom suppression / RTL detection).
[[nodiscard]] ScriptBehavior detect_script_behavior(std::string_view utf8_text) noexcept;

class KineticLyricsEngine {
public:
    void load_lines(std::vector<LyricLine> lines);
    void set_config(LyricsStyleConfig config) noexcept { config_ = config; }

    // Advance physics spring by dt_sec toward playback_sec and return visible rendered lines.
    [[nodiscard]] std::vector<RenderedLyricLine> evaluate(double playback_sec, double dt_sec);

    // Zero-lag click-to-seek: returns start_sec for clicked line index.
    [[nodiscard]] std::optional<double> seek_target_for_line(std::size_t line_index) const noexcept;

private:
    std::vector<LyricLine> lines_;
    LyricsStyleConfig config_{};
    double spring_pos_{0.0};
    double spring_vel_{0.0};
    std::size_t last_active_line_{0};
};

} // namespace betteram::core
