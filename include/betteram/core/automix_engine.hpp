#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace betteram::core {

enum class HarmonicCompatibility : std::uint8_t {
    ExactMatch = 0,       // Same Camelot code (e.g. 8A -> 8A)
    AdjacentEnergy = 1,   // +/- 1 on wheel or relative major/minor (8A -> 9A, 7A, 8B)
    CompatibleJump = 2,   // +2 energy boost or diagonal mix
    Clash = 3,            // Dissonant key pair (avoid long harmonic overlap)
    Unknown = 4,
};

struct CamelotKey {
    std::uint8_t number{0}; // 1..12
    char mode{'A'};         // 'A' (minor) or 'B' (major)
};

[[nodiscard]] std::optional<CamelotKey> parse_camelot_key(std::string_view key) noexcept;
[[nodiscard]] HarmonicCompatibility evaluate_camelot_compatibility(
    std::string_view key_a,
    std::string_view key_b) noexcept;

enum class TransitionArchetype : std::uint8_t {
    GaplessAlbumLock = 0, // Consecutive album tracks / classical
    BassSwapCrossover,    // Harmonic & beat-locked club bass handoff
    HighPassWash,         // Smooth high-to-low filter wash
    TightRadioCut,        // Clean bar-aligned punch-in for clashing keys
    AmbientEchoTail,      // Unmatched tempos: graceful echo out on phrase end
    VinylBrake,           // Deliberate rhythmic brake into next downbeat
};

struct TrackMixMetadata {
    std::string track_id;
    std::string album_id;
    std::uint32_t track_number{0};
    std::string genre;
    double duration_sec{0.0};
    double bpm{0.0};
    std::string camelot_key;
    double outro_start_sec{0.0};
    double intro_end_sec{0.0};
    double vocal_density_outro{0.0}; // [0, 1]
    double vocal_density_intro{0.0}; // [0, 1]
    bool is_local_unmatched{false};
};

struct MixPlan {
    TransitionArchetype archetype{TransitionArchetype::GaplessAlbumLock};
    HarmonicCompatibility harmonic{HarmonicCompatibility::Unknown};
    double mix_start_sec{0.0};
    double next_entry_sec{0.0};
    double overlap_sec{0.0};
    double stretch_ratio{1.0}; // [0.92, 1.08]
    std::string rationale;
};

[[nodiscard]] MixPlan plan_automix_transition(
    const TrackMixMetadata& current,
    const TrackMixMetadata& next,
    std::optional<TransitionArchetype> user_override = std::nullopt);

// Live "Mix Now" interactive cue: locks immediately to next bar boundary after playback_sec.
[[nodiscard]] MixPlan plan_mix_now_cue(
    const TrackMixMetadata& current,
    const TrackMixMetadata& next,
    double playback_sec,
    std::optional<TransitionArchetype> user_override = std::nullopt);

// Interactive Structural Phrase & Energy Scrubber model
struct PhraseMarker {
    double normalized_pos{0.0}; // [0, 1]
    std::string label;          // "Intro", "Chorus", "Drop", "AutoMix Cue"
    bool is_automix_cue{false};
};

struct ScrubberRibbon {
    std::vector<float> energy_bins; // Normalized [0, 1] loudness envelope bins
    std::vector<PhraseMarker> markers;
};

[[nodiscard]] ScrubberRibbon build_phrase_scrubber(
    const std::vector<float>& raw_loudness_samples,
    std::size_t target_bins,
    const TrackMixMetadata& track,
    const std::optional<MixPlan>& active_plan = std::nullopt);

} // namespace betteram::core
