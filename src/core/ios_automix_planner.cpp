#include "betteram/core/ios_automix_planner.hpp"

#include "betteram/core/dj_automix_dsp.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <string_view>

namespace betteram::core {

namespace {

std::string normalize_ascii(std::string_view input) {
    std::size_t begin = 0;
    std::size_t end = input.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(input[begin])) != 0) {
        ++begin;
    }
    while (end > begin && std::isspace(static_cast<unsigned char>(input[end - 1u])) != 0) {
        --end;
    }
    std::string out;
    out.reserve(end - begin);
    for (std::size_t i = begin; i < end; ++i) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(input[i]))));
    }
    return out;
}

bool is_gapless_genre(std::string_view genre) {
    const std::string g = normalize_ascii(genre);
    return g.find("classical") != std::string::npos ||
           g.find("opera") != std::string::npos ||
           g.find("soundtrack") != std::string::npos ||
           g.find("spoken") != std::string::npos ||
           g.find("audiobook") != std::string::npos;
}

bool has_usable_bpm(const TrackMixProfile& t) noexcept {
    if (!std::isfinite(t.bpm) || t.bpm < 40.0 || t.bpm > 240.0) return false;
    // Allow bpm_conf == 0.0 for caller-provided metadata; reject explicitly low analyzer confidence.
    if (t.bpm_conf > 0.0 && t.bpm_conf < 0.18) return false;
    return true;
}

bool has_usable_camelot(const TrackMixProfile& t) noexcept {
    if (t.camelot_num < 1 || t.camelot_num > 12) return false;
    if (t.key_conf > 0.0 && t.key_conf < 0.25) return false;
    const char letter = static_cast<char>(std::toupper(static_cast<unsigned char>(t.camelot_letter)));
    return (letter == 'A' || letter == 'B');
}

std::string format_camelot_if_usable(const TrackMixProfile& t) {
    if (!has_usable_camelot(t)) return {};
    const char letter = static_cast<char>(std::toupper(static_cast<unsigned char>(t.camelot_letter)));
    return std::to_string(t.camelot_num) + std::string(1u, letter);
}

// Circle-of-fifths semitone nudge on the Camelot wheel:
// +1 Camelot step = +7 semitones (mod 12).
// Therefore +7 Camelot steps = 49 ≡ +1 semitone (nudge A up +1.0 to match B),
// and       +5 Camelot steps = 35 ≡ -1 semitone (nudge A down -1.0 to match B).
double compute_semitone_nudge(const TrackMixProfile& a, const TrackMixProfile& b, bool enabled) noexcept {
    if (!enabled || !has_usable_camelot(a) || !has_usable_camelot(b)) {
        return 0.0;
    }
    const int diff = (b.camelot_num - a.camelot_num + 12) % 12;
    if (diff == 7) return 1.0;
    if (diff == 5) return -1.0;
    return 0.0;
}

double compute_outro_tail_sec(const TrackMixProfile& a) noexcept {
    if (std::isfinite(a.outro_drop_sec) && a.outro_drop_sec > 0.0) {
        if (std::isfinite(a.duration_sec) && a.duration_sec > 0.0 &&
            a.outro_drop_sec > a.duration_sec * 0.5 &&
            a.outro_drop_sec < a.duration_sec) {
            return a.duration_sec - a.outro_drop_sec;
        }
        if (a.outro_drop_sec <= 60.0) {
            return a.outro_drop_sec;
        }
    }
    // Fallback to live rolling vs short-term loudness fade sensing
    if (a.rolling_energy_rms > 0.01 && a.short_energy_rms > 0.0 &&
        a.short_energy_rms < a.rolling_energy_rms * 0.65) {
        return 16.0;
    }
    return 0.0;
}

double compute_loudness_jump_db(const TrackMixProfile& a, const TrackMixProfile& b) noexcept {
    const double a_lufs = (std::isfinite(a.outro_lufs) && a.outro_lufs < -0.5)
        ? a.outro_lufs
        : (std::isfinite(a.avg_lufs) ? a.avg_lufs : -14.0);
    const double b_lufs = (std::isfinite(b.intro_lufs) && b.intro_lufs < -0.5)
        ? b.intro_lufs
        : (std::isfinite(b.avg_lufs) ? b.avg_lufs : -14.0);
    return std::clamp(b_lufs - a_lufs, -24.0, 24.0);
}

double snap_duration_to_bars(double target_sec, double bpm, double min_sec, double max_sec) noexcept {
    const double clamped_target = std::clamp(target_sec, min_sec, max_sec);
    if (!std::isfinite(bpm) || bpm < 40.0 || bpm > 240.0) {
        return clamped_target;
    }
    const double bar_sec = 240.0 / bpm;
    double best_sec = clamped_target;
    double best_err = 1e9;
    bool found = false;

    // Prefer musical 2-bar phrases first, then single bars, always staying inside [min_sec, max_sec].
    for (int step_bars : {2, 1}) {
        for (int bars = step_bars; bars <= 32; bars += step_bars) {
            const double cand = static_cast<double>(bars) * bar_sec;
            if (cand < min_sec || cand > max_sec) continue;
            const double err = std::abs(cand - clamped_target);
            if (err < best_err) {
                best_err = err;
                best_sec = cand;
                found = true;
            }
        }
        if (found) break;
    }
    return std::clamp(best_sec, min_sec, max_sec);
}

double compute_downbeat_bass_swap(double target_frac, double advance_time_sec, double bpm) noexcept {
    constexpr double kMinSwap = 0.40;
    constexpr double kMaxSwap = 0.55;
    const double clamped_target = std::clamp(target_frac, kMinSwap, kMaxSwap);

    if (!std::isfinite(bpm) || bpm < 40.0 || bpm > 240.0 || advance_time_sec < 1.0) {
        return clamped_target;
    }

    const double bar_sec = 240.0 / bpm;
    const double beat_sec = 60.0 / bpm;

    double best_frac = clamped_target;
    double best_err = 1e9;
    bool found = false;

    // Snap to nearest Song A downbeat (bar boundary) inside [0.40, 0.55]
    for (int bar = 1; bar <= 24; ++bar) {
        const double frac = (static_cast<double>(bar) * bar_sec) / advance_time_sec;
        if (frac >= kMinSwap && frac <= kMaxSwap) {
            const double err = std::abs(frac - clamped_target);
            if (err < best_err) {
                best_err = err;
                best_frac = frac;
                found = true;
            }
        }
    }

    // If no full bar boundary lands inside [0.40, 0.55], snap to nearest beat boundary inside [0.40, 0.55]
    if (!found) {
        for (int beat = 1; beat <= 64; ++beat) {
            const double frac = (static_cast<double>(beat) * beat_sec) / advance_time_sec;
            if (frac >= kMinSwap && frac <= kMaxSwap) {
                const double err = std::abs(frac - clamped_target);
                if (err < best_err) {
                    best_err = err;
                    best_frac = frac;
                }
            }
        }
    }

    return std::clamp(best_frac, kMinSwap, kMaxSwap);
}

} // namespace

const char* dual_deck_archetype_label(DualDeckArchetype archetype) noexcept {
    switch (archetype) {
        case DualDeckArchetype::GaplessAlbumLock:
            return "Album Gapless";
        case DualDeckArchetype::BeatMatchedClubBlend:
            return "Beatmatch Bass-Swap";
        case DualDeckArchetype::HarmonicFilterSweep:
            return "Crossover Sweep";
        case DualDeckArchetype::EchoWashDropIn:
            return "Echo-Out Throw";
        case DualDeckArchetype::SmoothOverlap:
            return "Smooth Blend";
        case DualDeckArchetype::LoopRollDrop:
            return "Loop Roll Drop";
        case DualDeckArchetype::RhythmicStabTease:
            return "Rhythmic Stab Tease";
        case DualDeckArchetype::SoftJoinBloom:
            return "Soft Join Bloom";
    }
    return "Smooth Blend";
}

TapTransitionArchetype to_tap_archetype(DualDeckArchetype archetype) noexcept {
    switch (archetype) {
        case DualDeckArchetype::GaplessAlbumLock:
            return TapTransitionArchetype::PassThrough;
        case DualDeckArchetype::BeatMatchedClubBlend:
            return TapTransitionArchetype::BeatmatchBassSwap;
        case DualDeckArchetype::HarmonicFilterSweep:
            return TapTransitionArchetype::CrossoverSweep;
        case DualDeckArchetype::EchoWashDropIn:
            return TapTransitionArchetype::EchoOutThrow;
        case DualDeckArchetype::LoopRollDrop:
            return TapTransitionArchetype::LoopRollDrop;
        case DualDeckArchetype::RhythmicStabTease:
            return TapTransitionArchetype::RhythmicStabTease;
        case DualDeckArchetype::SoftJoinBloom:
        case DualDeckArchetype::SmoothOverlap:
            return TapTransitionArchetype::SoftJoinBloom;
    }
    return TapTransitionArchetype::SoftJoinBloom;
}

DualDeckTransitionPlan plan_ios_automix(
    const TrackMixProfile& a,
    const TrackMixProfile& b,
    DualDeckStyle style,
    const AutoMixPlannerOptions& options) {
    DualDeckTransitionPlan plan{};

    // Evaluate Camelot harmonic compatibility & optional ±1 semitone Harmonic Key-Lock nudge
    const std::string cam_a = format_camelot_if_usable(a);
    const std::string cam_b = format_camelot_if_usable(b);
    if (!cam_a.empty() && !cam_b.empty()) {
        plan.harmonic = evaluate_camelot_compatibility(cam_a, cam_b);
    } else {
        plan.harmonic = HarmonicCompatibility::Unknown;
    }

    plan.loudness_jump_db = compute_loudness_jump_db(a, b);
    const bool bpm_a_ok = has_usable_bpm(a);
    const bool bpm_b_ok = has_usable_bpm(b);
    const bool both_bpms_ok = bpm_a_ok && bpm_b_ok;
    const double ref_bpm = bpm_a_ok ? a.bpm : (bpm_b_ok ? b.bpm : 0.0);
    plan.beat_period_sec = (ref_bpm >= 40.0 && ref_bpm <= 240.0)
        ? std::clamp(60.0 / ref_bpm, 0.25, 1.25)
        : 0.50;
    plan.vocal_carve_depth_db =
        (a.outro_vocal_presence >= 0.45 || b.intro_vocal_presence >= 0.45) ? -4.5 : -3.5;

    // 1. Same-album continuity protection (respects options.skip_same_album) & gapless genres
    const std::string norm_album_a = normalize_ascii(a.album);
    const std::string norm_album_b = normalize_ascii(b.album);
    const bool same_album = !norm_album_a.empty() && norm_album_a == norm_album_b;
    const bool consecutive_or_unknown_track_num =
        (a.track_number > 0u && b.track_number > 0u)
            ? (b.track_number == a.track_number + 1u)
            : true;
    const bool same_album_lock = options.skip_same_album && same_album && consecutive_or_unknown_track_num;

    const bool protected_genre =
        (style == DualDeckStyle::SmartAuto) &&
        (is_gapless_genre(a.genre) || is_gapless_genre(b.genre));

    if (same_album_lock || protected_genre) {
        plan.enable_overlap = false;
        plan.archetype = DualDeckArchetype::GaplessAlbumLock;
        plan.tap_archetype = TapTransitionArchetype::PassThrough;
        plan.advance_time_sec = 0.0;
        plan.track_b_cue_in_sec = 0.0;
        plan.tempo_ramp_target_ratio = 1.0;
        plan.semitone_nudge = 0.0;
        plan.bass_swap_point = 0.50;
        plan.tempo_compatible = false;
        plan.effective_bpm_delta_pct = 0.0;
        plan.rationale = same_album_lock
            ? "Consecutive tracks on the same album — preserving native gapless playback."
            : "Gapless-protected genre — preserving uninterrupted playback.";
        return plan;
    }

    // 2. Tempo analysis (half-time & double-time aware via compute_smart_tempo_ratio)
    double effective_delta = 0.0;
    if (both_bpms_ok) {
        const double unclamped_ratio = compute_smart_tempo_ratio(a.bpm, b.bpm, 1.0);
        effective_delta = std::abs(unclamped_ratio - 1.0);
    }
    plan.effective_bpm_delta_pct = effective_delta * 100.0;

    const bool bpm_compatible_14 = both_bpms_ok && (effective_delta <= 0.14);
    const bool bpm_large_jump = both_bpms_ok && (effective_delta > 0.16);
    plan.tempo_compatible = bpm_compatible_14;

    const bool key_compatible =
        (plan.harmonic == HarmonicCompatibility::ExactMatch ||
         plan.harmonic == HarmonicCompatibility::AdjacentEnergy ||
         plan.harmonic == HarmonicCompatibility::CompatibleJump);
    const bool key_clash = (plan.harmonic == HarmonicCompatibility::Clash);

    plan.semitone_nudge = compute_semitone_nudge(a, b, options.harmonic_key_lock);
    const bool key_locked_by_nudge = (std::abs(plan.semitone_nudge) > 0.5);

    const double outro_tail_sec = compute_outro_tail_sec(a);
    const bool has_long_outro = (outro_tail_sec >= 14.0);
    const bool abrupt_soft_ending =
        (a.rolling_energy_rms > 0.01 && a.short_energy_rms > 0.0 &&
         a.short_energy_rms < a.rolling_energy_rms * 0.45 &&
         std::isfinite(a.outro_drop_sec) && a.outro_drop_sec > 0.0 && outro_tail_sec < 6.0);

    // 3. Archetype selection & dynamic advance_time_sec (6.0..24.0 s)
    double swap_target = 0.48;

    if (style == DualDeckStyle::ClubBeatmatch) {
        plan.archetype = DualDeckArchetype::BeatMatchedClubBlend;
        const double desired = has_long_outro ? std::clamp(outro_tail_sec, 14.0, 22.0) : 14.0;
        plan.advance_time_sec = snap_duration_to_bars(desired, ref_bpm, 10.0, 22.0);
        plan.tempo_ramp_target_ratio = both_bpms_ok ? compute_smart_tempo_ratio(a.bpm, b.bpm, 0.08) : 1.0;
        swap_target = 0.50;
        plan.rationale = "Club Beatmatch style: pitch-locked tempo sync + LR4 bass-swap.";
    } else if (style == DualDeckStyle::EchoThrow) {
        plan.archetype = DualDeckArchetype::EchoWashDropIn;
        const double desired = (outro_tail_sec > 0.0) ? std::clamp(outro_tail_sec * 0.55, 6.0, 10.0) : 7.5;
        plan.advance_time_sec = snap_duration_to_bars(desired, ref_bpm, 6.0, 10.0);
        plan.tempo_ramp_target_ratio = 1.0;
        plan.semitone_nudge = 0.0;
        swap_target = 0.44;
        plan.rationale = "Echo Throw style: beat-synced stereo ping-pong echo tail into Track B.";
    } else if (style == DualDeckStyle::CrossoverSweep) {
        plan.archetype = DualDeckArchetype::HarmonicFilterSweep;
        const double desired = (outro_tail_sec >= 10.0) ? std::clamp(outro_tail_sec * 0.65, 7.0, 12.0) : 8.5;
        plan.advance_time_sec = snap_duration_to_bars(desired, ref_bpm, 6.0, 12.0);
        plan.tempo_ramp_target_ratio = (both_bpms_ok && !bpm_large_jump)
            ? compute_smart_tempo_ratio(a.bpm, b.bpm, 0.08)
            : 1.0;
        swap_target = 0.46;
        plan.rationale = "Crossover Sweep style: steep moving LPF/HPF spectral DJ handoff.";
    } else if (style == DualDeckStyle::LoopDrop) {
        plan.archetype = DualDeckArchetype::LoopRollDrop;
        const double desired = 9.0;
        plan.advance_time_sec = snap_duration_to_bars(desired, ref_bpm, 7.0, 12.0);
        plan.tempo_ramp_target_ratio = (both_bpms_ok && !bpm_large_jump)
            ? compute_smart_tempo_ratio(a.bpm, b.bpm, 0.08)
            : 1.0;
        swap_target = 0.50;
        plan.rationale = "Loop Drop style: 1 -> 1/2 -> 1/4 -> 1/8 bar loop roll wash into Track B drop.";
    } else if (style == DualDeckStyle::SmoothCrossfade) {
        plan.archetype = DualDeckArchetype::SmoothOverlap;
        const double desired = has_long_outro ? std::clamp(outro_tail_sec, 12.0, 18.0) : 11.5;
        plan.advance_time_sec = snap_duration_to_bars(desired, ref_bpm, 9.0, 18.0);
        plan.tempo_ramp_target_ratio = (both_bpms_ok && !bpm_large_jump)
            ? compute_smart_tempo_ratio(a.bpm, b.bpm, 0.08)
            : 1.0;
        swap_target = 0.48;
        plan.rationale = "Smooth Crossfade style: transparent equal-power dual-deck blend.";
    } else {
        // DualDeckStyle::SmartAuto: deterministic selection across all 6 DJ archetypes
        if (options.allow_creative_archetypes && (plan.loudness_jump_db >= 6.0 || abrupt_soft_ending)) {
            plan.archetype = DualDeckArchetype::SoftJoinBloom;
            const double desired = 8.0;
            plan.advance_time_sec = snap_duration_to_bars(desired, ref_bpm, 6.5, 10.0);
            plan.tempo_ramp_target_ratio = (both_bpms_ok && !bpm_large_jump)
                ? compute_smart_tempo_ratio(a.bpm, b.bpm, 0.08)
                : 1.0;
            swap_target = 0.48;
            plan.rationale = "Large loudness jump or soft ending — using Soft Join Bloom with LUFS trim + 2.8 kHz LPF opening.";
        } else if (bpm_large_jump) {
            plan.archetype = DualDeckArchetype::EchoWashDropIn;
            const double desired = (outro_tail_sec >= 12.0) ? 8.0 : 7.0;
            plan.advance_time_sec = snap_duration_to_bars(desired, ref_bpm, 6.0, 8.5);
            plan.tempo_ramp_target_ratio = 1.0;
            plan.semitone_nudge = 0.0;
            swap_target = 0.44;
            plan.rationale = "Large tempo delta (>16%) — using tight Echo-Out Throw without pitch distortion.";
        } else if (key_clash && !key_locked_by_nudge) {
            plan.archetype = DualDeckArchetype::HarmonicFilterSweep;
            const double desired = 7.5;
            plan.advance_time_sec = snap_duration_to_bars(desired, ref_bpm, 6.0, 8.5);
            plan.tempo_ramp_target_ratio = both_bpms_ok
                ? compute_smart_tempo_ratio(a.bpm, b.bpm, 0.08)
                : 1.0;
            swap_target = 0.45;
            plan.rationale = "Camelot key clash — using tight Crossover Sweep to avoid tonal collision.";
        } else if (options.allow_creative_archetypes &&
                   bpm_compatible_14 &&
                   a.bpm >= 115.0 &&
                   outro_tail_sec >= 8.0 && outro_tail_sec < 14.0 &&
                   a.outro_vocal_presence > 0.0 && a.outro_vocal_presence <= 0.30 &&
                   (plan.loudness_jump_db >= 1.5 || effective_delta > 0.05)) {
            plan.archetype = DualDeckArchetype::LoopRollDrop;
            plan.advance_time_sec = snap_duration_to_bars(9.5, ref_bpm, 7.5, 12.0);
            plan.tempo_ramp_target_ratio = compute_smart_tempo_ratio(a.bpm, b.bpm, 0.08);
            swap_target = 0.50;
            plan.rationale = "Clean instrumental high-energy outro — building Loop Roll Drop into Track B.";
        } else if (options.allow_creative_archetypes &&
                   both_bpms_ok &&
                   a.bpm >= 105.0 && b.bpm >= 105.0 &&
                   effective_delta <= 0.045 &&
                   (key_compatible || key_locked_by_nudge) &&
                   !has_long_outro &&
                   b.first_beat_sec > 0.0 && b.first_beat_sec <= 0.60) {
            plan.archetype = DualDeckArchetype::RhythmicStabTease;
            plan.advance_time_sec = snap_duration_to_bars(10.0, ref_bpm, 8.0, 12.5);
            plan.tempo_ramp_target_ratio = compute_smart_tempo_ratio(a.bpm, b.bpm, 0.08);
            swap_target = 0.50;
            plan.rationale = "Upbeat close-BPM harmonic pair — using Rhythmic Stab Tease before full drop.";
        } else if (bpm_compatible_14 && (key_compatible || key_locked_by_nudge) && has_long_outro) {
            plan.archetype = DualDeckArchetype::BeatMatchedClubBlend;
            const double key_bonus = (plan.harmonic == HarmonicCompatibility::ExactMatch ||
                                      plan.harmonic == HarmonicCompatibility::AdjacentEnergy)
                ? 1.5
                : 0.0;
            const double desired = std::clamp(outro_tail_sec + key_bonus, 14.0, 22.0);
            plan.advance_time_sec = snap_duration_to_bars(desired, ref_bpm, 14.0, 22.0);
            plan.tempo_ramp_target_ratio = compute_smart_tempo_ratio(a.bpm, b.bpm, 0.08);
            swap_target = 0.50;
            plan.rationale = key_locked_by_nudge
                ? "Compatible BPM + Harmonic Key-Lock (±1 semitone) + extended outro — long Beatmatch Bass-Swap."
                : "Compatible BPM + Camelot key + extended outro — long Beatmatch Bass-Swap.";
        } else if (bpm_compatible_14 && (key_compatible || key_locked_by_nudge)) {
            plan.archetype = DualDeckArchetype::BeatMatchedClubBlend;
            const double base = (outro_tail_sec >= 9.0)
                ? std::clamp(outro_tail_sec, 9.0, 14.0)
                : ((plan.harmonic == HarmonicCompatibility::ExactMatch ||
                    plan.harmonic == HarmonicCompatibility::AdjacentEnergy)
                       ? 12.0
                       : 10.5);
            plan.advance_time_sec = snap_duration_to_bars(base, ref_bpm, 9.0, 14.0);
            plan.tempo_ramp_target_ratio = compute_smart_tempo_ratio(a.bpm, b.bpm, 0.08);
            swap_target = 0.48;
            plan.rationale = key_locked_by_nudge
                ? "Compatible BPM + Harmonic Key-Lock (±1 semitone) — Beatmatch Bass-Swap."
                : "Compatible BPM + Camelot key — standard Beatmatch Bass-Swap.";
        } else {
            // Partial/unknown metadata or 14%..16% borderline tempo match
            plan.archetype = DualDeckArchetype::SmoothOverlap;
            const double base = (outro_tail_sec >= 9.0) ? std::clamp(outro_tail_sec, 9.0, 14.0) : 10.5;
            plan.advance_time_sec = snap_duration_to_bars(base, ref_bpm, 9.0, 14.0);
            plan.tempo_ramp_target_ratio = (both_bpms_ok && !bpm_large_jump)
                ? compute_smart_tempo_ratio(a.bpm, b.bpm, 0.08)
                : 1.0;
            swap_target = 0.48;
            plan.rationale = "Smooth equal-power dual-deck blend.";
        }
    }

    plan.tap_archetype = to_tap_archetype(plan.archetype);

    // Safety bounds on advance_time_sec: global [6.0..24.0] and never swallow >45% of a short track
    plan.advance_time_sec = std::clamp(plan.advance_time_sec, 6.0, 24.0);
    if (std::isfinite(a.duration_sec) && a.duration_sec > 0.0) {
        const double max_a = std::max(6.0, a.duration_sec * 0.45);
        plan.advance_time_sec = std::min(plan.advance_time_sec, max_a);
    }
    if (std::isfinite(b.duration_sec) && b.duration_sec > 0.0) {
        const double max_b = std::max(6.0, b.duration_sec * 0.45);
        plan.advance_time_sec = std::min(plan.advance_time_sec, max_b);
    }

    // 4. Trim dead silent intro > 0.35s on Track B (keep 50 ms transient headroom, clamped <= 8.0 s)
    if (std::isfinite(b.intro_silence_sec) && b.intro_silence_sec > 0.35) {
        double cue = std::clamp(b.intro_silence_sec - 0.05, 0.30, 8.0);
        if (std::isfinite(b.duration_sec) && b.duration_sec > 0.0) {
            cue = std::min(cue, b.duration_sec * 0.25);
        }
        plan.track_b_cue_in_sec = std::clamp(cue, 0.0, 8.0);
    } else {
        plan.track_b_cue_in_sec = 0.0;
    }

    // 5. Guarantee tempo_ramp_target_ratio stays cleanly within organic ±8% envelope
    plan.tempo_ramp_target_ratio = std::clamp(plan.tempo_ramp_target_ratio, 0.92, 1.08);

    // 6. Downbeat-snapped bass swap point in [0.40..0.55]
    plan.bass_swap_point = compute_downbeat_bass_swap(swap_target, plan.advance_time_sec, ref_bpm);
    plan.enable_overlap = true;

    return plan;
}

} // namespace betteram::core
