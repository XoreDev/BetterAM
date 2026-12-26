#pragma once

#include "betteram/core/automix_engine.hpp"
#include "betteram/core/tap_transition_dsp.hpp"

#include <cstdint>
#include <string>

namespace betteram::core {

enum class DualDeckStyle : std::uint8_t {
    SmartAuto = 0,
    ClubBassSwap = 1,
    ClubBeatmatch = 1,   // Alias for ClubBassSwap
    EchoWash = 2,
    EchoThrow = 2,       // Alias for EchoWash
    SmoothOverlap = 3,
    SmoothCrossfade = 3, // Alias for SmoothOverlap
    CrossoverSweep = 4,  // Forced spectral LPF-down / HPF-opening handoff
    LoopDrop = 5,        // Forced 1 -> 1/2 -> 1/4 -> 1/8 bar loop roll drop
};

enum class DualDeckArchetype : std::uint8_t {
    GaplessAlbumLock = 0,     // Consecutive tracks on same album / protected gapless genre -> Tap PassThrough (0)
    BeatMatchedClubBlend = 1, // Compatible BPM + compatible key -> Tap BeatmatchBassSwap (1)
    HarmonicFilterSweep = 2,  // Tempo compatible, keys clash -> Tap CrossoverSweep (2)
    EchoWashDropIn = 3,       // Large tempo jump (>16%) or non-rhythmic -> Tap EchoOutThrow (3)
    SmoothOverlap = 4,        // Transparent equal-power dual-deck blend -> Tap SoftJoinBloom (6)
    LoopRollDrop = 5,         // High-energy rhythmic buildup drop -> Tap LoopRollDrop (4)
    RhythmicStabTease = 6,    // Upbeat close-BPM (>=105 BPM) on-beat tease -> Tap RhythmicStabTease (5)
    SoftJoinBloom = 7,        // Soft/abrupt ending or large loudness jump (>=6 dB) -> Tap SoftJoinBloom (6)
};

struct AutoMixPlannerOptions {
    bool skip_same_album{true};          // Preserve native gapless playback on same-album tracks
    bool harmonic_key_lock{true};        // Allow ±1 semitone pitch nudge when keys are 1 semitone apart
    bool allow_creative_archetypes{true};// Enable LoopRollDrop, RhythmicStabTease, and SoftJoinBloom in SmartAuto
};

struct TrackMixProfile {
    std::string title;
    std::string artist;
    std::string album;
    std::uint32_t track_number{0};
    std::string genre;

    double duration_sec{0.0};         // Total track duration in seconds (0 if unknown)
    double bpm{0.0};                  // Estimated BPM (0 if unknown)
    double bpm_conf{0.0};             // [0..1] confidence (0 treated as caller-supplied when bpm > 0)
    int camelot_num{0};               // 1..12 (0 = unknown)
    char camelot_letter{'A'};         // 'A' (minor) or 'B' (major)
    double key_conf{0.0};             // [0..1] confidence (0 treated as caller-supplied when camelot_num in 1..12)

    double intro_silence_sec{0.0};    // Leading silence duration where RMS < -48 dBFS
    double first_beat_sec{0.0};       // First strong beat offset (sec)
    double outro_drop_sec{0.0};       // Outro drop timestamp (e.g. duration_sec - 18.0) or tail length (sec); 0 = unknown
    double rolling_energy_rms{0.0};   // Long-term rolling loudness RMS
    double short_energy_rms{0.0};     // Short-term recent loudness RMS
    double avg_lufs{-14.0};           // Integrated track loudness (LUFS)

    double intro_lufs{0.0};           // Intro loudness (LUFS, 0.0 = unknown -> falls back to avg_lufs)
    double outro_lufs{0.0};           // Outro loudness (LUFS, 0.0 = unknown -> falls back to avg_lufs)
    double intro_vocal_presence{0.0}; // [0..1] Track B intro vocal presence (0.0 = unknown)
    double outro_vocal_presence{0.0}; // [0..1] Track A outro vocal presence (0.0 = unknown)
};

struct DualDeckTransitionPlan {
    bool enable_overlap{true};
    DualDeckArchetype archetype{DualDeckArchetype::SmoothOverlap};
    HarmonicCompatibility harmonic{HarmonicCompatibility::Unknown};
    double advance_time_sec{0.0};        // Dynamic overlap window before Track A ends (0.0 if gapless, else [6.0..24.0])
    double track_b_cue_in_sec{0.0};      // Seek offset into Track B trimming silent intro > 0.35s (clamped [0.0..8.0])
    double tempo_ramp_target_ratio{1.0}; // Half/double-time aware tempo ratio clamped to [0.92..1.08]
    double bass_swap_point{0.50};        // Downbeat-snapped bass swap progress in [0.40..0.55]
    bool tempo_compatible{false};        // True when effective BPM delta <= 14% (after half/double-time)
    double effective_bpm_delta_pct{0.0}; // Effective percentage BPM gap after half/double-time folding
    std::string rationale;

    TapTransitionArchetype tap_archetype{TapTransitionArchetype::SoftJoinBloom}; // Direct 0..6 archetype for TapTransitionDsp / SHM
    double semitone_nudge{0.0};          // -1.0, 0.0, or +1.0 for Harmonic Key-Lock
    double loudness_jump_db{0.0};        // Track B intro/avg LUFS minus Track A outro/avg LUFS
    double beat_period_sec{0.5};         // 60.0 / ref_bpm clamped to [0.25..1.25] (default 0.5s = 120 BPM)
    double vocal_carve_depth_db{-3.5};   // Mid-carve depth at 2.2 kHz on OutgoingA
};

[[nodiscard]] const char* dual_deck_archetype_label(DualDeckArchetype archetype) noexcept;
[[nodiscard]] TapTransitionArchetype to_tap_archetype(DualDeckArchetype archetype) noexcept;

// Pure deterministic BetterAM AutoMix dual-deck transition planner.
[[nodiscard]] DualDeckTransitionPlan plan_ios_automix(
    const TrackMixProfile& a,
    const TrackMixProfile& b,
    DualDeckStyle style = DualDeckStyle::SmartAuto,
    const AutoMixPlannerOptions& options = {});

} // namespace betteram::core
