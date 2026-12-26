#pragma once

#include "betteram/core/dj_automix_dsp.hpp"

#include <cstddef>

namespace betteram::core {

struct TrackIntroAnalysis {
    bool valid{false};
    double bpm{0.0};                         // Estimated tempo in BPM (0.0 if undetermined)
    double bpm_conf{0.0};                    // [0..1] autocorrelation tempo confidence
    DjKeyEstimate key{0, true, 0, '\0', 0.0f}; // Pitch class, major/minor, Camelot (0 = undetermined, 1..12, 'A'/'B'), confidence
    double intro_silence_sec{0.0};           // Leading silence duration where frame RMS < -48 dBFS
    double first_beat_sec{0.0};              // First strong bass/onset beat offset (>= intro_silence_sec)
    double avg_lufs{-70.0};                  // Integrated K-weighted gated loudness estimate (LUFS)
};

// Pure portable PCM intro analyzer for Up Next lookahead and track_analysis caching.
// Accepts interleaved stereo 32-bit float PCM (L, R, L, R, ...).
[[nodiscard]] TrackIntroAnalysis analyze_intro_pcm(
    const float* interleaved_lr,
    std::size_t frames,
    double sample_rate_hz);

} // namespace betteram::core
