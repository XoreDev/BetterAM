#include "betteram/core/automix_engine.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>

namespace betteram::core {

namespace {

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& ch : out) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return out;
}

bool is_gapless_protected_genre(std::string_view genre) {
    const std::string g = to_lower_ascii(genre);
    return g.find("classical") != std::string::npos ||
           g.find("opera") != std::string::npos ||
           g.find("soundtrack") != std::string::npos ||
           g.find("spoken") != std::string::npos;
}

// Compute effective tempo ratio accounting for half-time / double-time (e.g. 70 BPM <-> 140 BPM).
double best_tempo_ratio(double bpm_a, double bpm_b) noexcept {
    if (bpm_a <= 20.0 || bpm_b <= 20.0) return 0.0;
    double best = bpm_b / bpm_a;
    for (const double mult : {0.5, 2.0}) {
        const double cand = (bpm_b * mult) / bpm_a;
        if (std::abs(cand - 1.0) < std::abs(best - 1.0)) {
            best = cand;
        }
    }
    return best;
}

} // namespace

std::optional<CamelotKey> parse_camelot_key(std::string_view key) noexcept {
    if (key.size() < 2 || key.size() > 3) return std::nullopt;
    const char mode = static_cast<char>(std::toupper(static_cast<unsigned char>(key.back())));
    if (mode != 'A' && mode != 'B') return std::nullopt;

    int num = 0;
    for (std::size_t i = 0; i + 1 < key.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(key[i]))) return std::nullopt;
        num = num * 10 + (key[i] - '0');
    }
    if (num < 1 || num > 12) return std::nullopt;
    return CamelotKey{static_cast<std::uint8_t>(num), mode};
}

HarmonicCompatibility evaluate_camelot_compatibility(
    std::string_view key_a,
    std::string_view key_b) noexcept {
    const auto a = parse_camelot_key(key_a);
    const auto b = parse_camelot_key(key_b);
    if (!a || !b) return HarmonicCompatibility::Unknown;

    const int diff = (static_cast<int>(b->number) - static_cast<int>(a->number) + 12) % 12;
    const int ring_dist = std::min(diff, 12 - diff);

    if (ring_dist == 0 && a->mode == b->mode) return HarmonicCompatibility::ExactMatch;
    if ((ring_dist == 0 && a->mode != b->mode) || (ring_dist == 1 && a->mode == b->mode)) {
        return HarmonicCompatibility::AdjacentEnergy;
    }
    if (ring_dist == 2 && a->mode == b->mode) return HarmonicCompatibility::CompatibleJump;
    return HarmonicCompatibility::Clash;
}

MixPlan plan_automix_transition(
    const TrackMixMetadata& current,
    const TrackMixMetadata& next,
    std::optional<TransitionArchetype> user_override) {
    MixPlan plan{};
    plan.harmonic = evaluate_camelot_compatibility(current.camelot_key, next.camelot_key);

    // Protect consecutive album tracks, classical/spoken genres, and unmatched local files.
    const bool same_album_consecutive =
        !current.album_id.empty() && current.album_id == next.album_id &&
        current.track_number > 0 && next.track_number == current.track_number + 1;

    if (!user_override &&
        (same_album_consecutive || is_gapless_protected_genre(current.genre) ||
         is_gapless_protected_genre(next.genre) || next.is_local_unmatched)) {
        plan.archetype = TransitionArchetype::GaplessAlbumLock;
        plan.mix_start_sec = std::max(0.0, current.duration_sec);
        plan.next_entry_sec = 0.0;
        plan.overlap_sec = 0.0;
        plan.stretch_ratio = 1.0;
        plan.rationale = "Preserved native gapless playback for album/classical continuity.";
        return plan;
    }

    const double ratio = best_tempo_ratio(current.bpm, next.bpm);
    const bool beat_lockable = (ratio >= 0.92 && ratio <= 1.08);
    const bool vocal_clash = (current.vocal_density_outro > 0.35 && next.vocal_density_intro > 0.35);

    if (user_override) {
        plan.archetype = *user_override;
    } else if (!beat_lockable) {
        plan.archetype = TransitionArchetype::AmbientEchoTail;
    } else if (plan.harmonic == HarmonicCompatibility::Clash || vocal_clash) {
        plan.archetype = TransitionArchetype::TightRadioCut;
    } else if (plan.harmonic == HarmonicCompatibility::ExactMatch ||
               plan.harmonic == HarmonicCompatibility::AdjacentEnergy) {
        plan.archetype = TransitionArchetype::BassSwapCrossover;
    } else {
        plan.archetype = TransitionArchetype::HighPassWash;
    }

    plan.stretch_ratio = beat_lockable ? std::clamp(ratio, 0.92, 1.08) : 1.0;

    const double bar_sec = (current.bpm > 20.0) ? (240.0 / current.bpm) : 2.0;
    double desired_overlap = 4.0 * bar_sec;
    if (plan.archetype == TransitionArchetype::TightRadioCut || plan.archetype == TransitionArchetype::VinylBrake) {
        desired_overlap = std::clamp(1.0 * bar_sec, 1.5, 4.0);
    } else if (plan.archetype == TransitionArchetype::AmbientEchoTail) {
        desired_overlap = std::clamp(2.0 * bar_sec, 2.5, 6.0);
    } else {
        // Cap in seconds so slow 60 BPM ballads never cut 30-40 seconds off the final chorus!
        desired_overlap = std::clamp(desired_overlap, 4.0, 14.0);
    }

    const double safe_outro = (current.outro_start_sec > 0.0 && current.outro_start_sec < current.duration_sec)
                                  ? current.outro_start_sec
                                  : std::max(0.0, current.duration_sec - desired_overlap);
    plan.mix_start_sec = std::clamp(safe_outro, std::max(0.0, current.duration_sec - 16.0), std::max(0.0, current.duration_sec - 1.0));
    plan.overlap_sec = std::min(desired_overlap, std::max(0.5, current.duration_sec - plan.mix_start_sec));
    plan.next_entry_sec = std::clamp(next.intro_end_sec > desired_overlap ? (next.intro_end_sec - desired_overlap) : 0.0, 0.0, std::max(0.0, next.duration_sec * 0.25));
    plan.rationale = beat_lockable
                         ? "Beat-locked harmonic transition within +/-8% stretch envelope."
                         : "Tempo delta exceeds stretch cap; using bar-aligned echo wash.";
    return plan;
}

MixPlan plan_mix_now_cue(
    const TrackMixMetadata& current,
    const TrackMixMetadata& next,
    double playback_sec,
    std::optional<TransitionArchetype> user_override) {
    MixPlan plan = plan_automix_transition(current, next, user_override);
    if (plan.archetype == TransitionArchetype::GaplessAlbumLock) {
        plan.archetype = TransitionArchetype::HighPassWash;
    }

    const double bar_sec = (current.bpm > 20.0) ? (240.0 / current.bpm) : 2.0;
    const double next_bar = std::ceil(std::max(0.0, playback_sec + 0.25) / bar_sec) * bar_sec;
    plan.mix_start_sec = std::min(next_bar, std::max(0.0, current.duration_sec - 1.5));
    plan.overlap_sec = std::clamp(2.0 * bar_sec, 2.0, std::max(2.0, current.duration_sec - plan.mix_start_sec));
    plan.rationale = "User-triggered Mix Now locked to next downbeat bar boundary.";
    return plan;
}

ScrubberRibbon build_phrase_scrubber(
    const std::vector<float>& raw_loudness_samples,
    std::size_t target_bins,
    const TrackMixMetadata& track,
    const std::optional<MixPlan>& active_plan) {
    ScrubberRibbon ribbon{};
    const std::size_t bins = std::clamp<std::size_t>(target_bins, 8, 256);
    ribbon.energy_bins.assign(bins, 0.25f);

    if (!raw_loudness_samples.empty()) {
        float min_v = raw_loudness_samples.front();
        float max_v = raw_loudness_samples.front();
        for (float v : raw_loudness_samples) {
            min_v = std::min(min_v, v);
            max_v = std::max(max_v, v);
        }
        const float span = std::max(1e-4f, max_v - min_v);
        for (std::size_t b = 0; b < bins; ++b) {
            const std::size_t start = (b * raw_loudness_samples.size()) / bins;
            const std::size_t end = std::max(start + 1, ((b + 1) * raw_loudness_samples.size()) / bins);
            float sum = 0.0f;
            for (std::size_t i = start; i < end && i < raw_loudness_samples.size(); ++i) {
                sum += (raw_loudness_samples[i] - min_v) / span;
            }
            ribbon.energy_bins[b] = std::clamp(sum / static_cast<float>(end - start), 0.08f, 1.0f);
        }
    }

    if (track.duration_sec > 1.0) {
        if (track.intro_end_sec > 0.5 && track.intro_end_sec < track.duration_sec) {
            ribbon.markers.push_back(PhraseMarker{
                .normalized_pos = std::clamp(track.intro_end_sec / track.duration_sec, 0.0, 1.0),
                .label = "Drop",
                .is_automix_cue = false,
            });
        }
        if (active_plan && active_plan->archetype != TransitionArchetype::GaplessAlbumLock) {
            ribbon.markers.push_back(PhraseMarker{
                .normalized_pos = std::clamp(active_plan->mix_start_sec / track.duration_sec, 0.0, 1.0),
                .label = "AutoMix Cue",
                .is_automix_cue = true,
            });
        }
    }

    return ribbon;
}

} // namespace betteram::core
