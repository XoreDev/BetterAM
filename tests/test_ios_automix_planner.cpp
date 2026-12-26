#include "betteram/core/ios_automix_planner.hpp"
#include "betteram/core/state_store.hpp"
#include "betteram/core/track_analyzer.hpp"
#include "../src/runtime/track_b_analyzer.hpp"
#include "test_framework.hpp"

#include <cmath>
#include <filesystem>
#include <limits>
#include <numbers>
#include <string>
#include <vector>

using namespace betteram::core;

BETTERAM_TEST(track_analysis_sqlite_round_trip_and_persistence) {
    // 1. In-memory round-trip & conflict update
    {
        StateStore store;
        std::string err;
        BETTERAM_CHECK(store.open(":memory:", &err));
        BETTERAM_CHECK_EQ(store.schema_version(), 1);

        const std::string key = make_track_analysis_key("  Midnight City ", "M83");
        BETTERAM_CHECK_EQ(key, std::string("midnight city|m83"));
        BETTERAM_CHECK(!store.get_track_analysis(key).has_value());

        const TrackAnalysisRecord rec{
            .track_key = key,
            .bpm = 105.0,
            .bpm_conf = 0.88,
            .camelot_num = 12,
            .camelot_letter = "B",
            .key_conf = 0.74,
            .intro_silence_sec = 0.65,
            .first_beat_sec = 0.80,
            .outro_drop_sec = 224.5,
            .avg_lufs = -8.6,
            .updated_at = 1760000100,
        };
        BETTERAM_CHECK(store.upsert_track_analysis(rec));

        const auto fetched = store.get_track_analysis(key);
        BETTERAM_CHECK(fetched.has_value());
        BETTERAM_CHECK_EQ(fetched->track_key, key);
        BETTERAM_CHECK_NEAR(fetched->bpm, 105.0, 1e-6);
        BETTERAM_CHECK_NEAR(fetched->bpm_conf, 0.88, 1e-6);
        BETTERAM_CHECK_EQ(fetched->camelot_num, 12);
        BETTERAM_CHECK_EQ(fetched->camelot_letter, std::string("B"));
        BETTERAM_CHECK_NEAR(fetched->key_conf, 0.74, 1e-6);
        BETTERAM_CHECK_NEAR(fetched->intro_silence_sec, 0.65, 1e-6);
        BETTERAM_CHECK_NEAR(fetched->first_beat_sec, 0.80, 1e-6);
        BETTERAM_CHECK_NEAR(fetched->outro_drop_sec, 224.5, 1e-6);
        BETTERAM_CHECK_NEAR(fetched->avg_lufs, -8.6, 1e-6);
        BETTERAM_CHECK_EQ(fetched->updated_at, 1760000100);

        // Update existing key via ON CONFLICT
        TrackAnalysisRecord updated = rec;
        updated.bpm = 105.2;
        updated.outro_drop_sec = 226.0;
        updated.updated_at = 1760000999;
        BETTERAM_CHECK(store.upsert_track_analysis(updated));

        const auto fetched2 = store.get_track_analysis(key);
        BETTERAM_CHECK(fetched2.has_value());
        BETTERAM_CHECK_NEAR(fetched2->bpm, 105.2, 1e-6);
        BETTERAM_CHECK_NEAR(fetched2->outro_drop_sec, 226.0, 1e-6);
        BETTERAM_CHECK_EQ(fetched2->updated_at, 1760000999);
    }

    // 2. Disk persistence across reopen in DELETE journal mode
    const auto temp_path = std::filesystem::temp_directory_path() / "betteram_test_track_analysis.db";
    std::error_code ec;
    std::filesystem::remove(temp_path, ec);

    {
        StateStore store;
        std::string err;
        BETTERAM_CHECK(store.open(temp_path.string(), &err));
        BETTERAM_CHECK(store.upsert_track_analysis(TrackAnalysisRecord{
            .track_key = "blinding lights|the weeknd",
            .bpm = 171.0,
            .bpm_conf = 0.92,
            .camelot_num = 4,
            .camelot_letter = "A",
            .key_conf = 0.81,
            .intro_silence_sec = 0.12,
            .first_beat_sec = 0.15,
            .outro_drop_sec = 186.0,
            .avg_lufs = -7.8,
            .updated_at = 1760001234,
        }));
    }

    {
        StateStore reopened;
        std::string err;
        BETTERAM_CHECK(reopened.open(temp_path.string(), &err));
        const auto persisted = reopened.get_track_analysis("blinding lights|the weeknd");
        BETTERAM_CHECK(persisted.has_value());
        BETTERAM_CHECK_NEAR(persisted->bpm, 171.0, 1e-6);
        BETTERAM_CHECK_EQ(persisted->camelot_num, 4);
        BETTERAM_CHECK_EQ(persisted->camelot_letter, std::string("A"));
        BETTERAM_CHECK_NEAR(persisted->avg_lufs, -7.8, 1e-6);
    }

    std::filesystem::remove(temp_path, ec);
}

BETTERAM_TEST(analyze_intro_pcm_detects_silence_124bpm_first_beat_and_a_minor_camelot_8) {
    constexpr double kFs = 48000.0;
    constexpr double kTwoPi = 2.0 * std::numbers::pi_v<double>;
    constexpr double kSilenceSec = 1.20;
    constexpr double kTotalSec = 8.50;
    constexpr double kTargetBpm = 124.0;
    constexpr double kBeatPeriod = 60.0 / kTargetBpm;

    const std::size_t total_frames = static_cast<std::size_t>(std::lround(kTotalSec * kFs));
    std::vector<float> pcm(total_frames * 2u, 0.0f);

    for (std::size_t i = 0; i < total_frames; ++i) {
        const double t = static_cast<double>(i) / kFs;
        if (t < kSilenceSec) {
            pcm[2u * i] = 0.0f;
            pcm[2u * i + 1u] = 0.0f;
            continue;
        }
        const double active_t = t - kSilenceSec;
        const double beat_pos = std::fmod(active_t, kBeatPeriod);
        const double kick = std::exp(-beat_pos * 28.0) * std::sin(kTwoPi * 72.0 * beat_pos) * 0.55;
        // A-minor triad: A3 (220 Hz), C4 (261.63 Hz), E4 (329.63 Hz) -> Camelot 8A
        const double triad = 0.20 * std::sin(kTwoPi * 220.0 * active_t) +
                             0.18 * std::sin(kTwoPi * 261.63 * active_t) +
                             0.18 * std::sin(kTwoPi * 329.63 * active_t);
        const float sample = static_cast<float>(kick + triad);
        pcm[2u * i] = sample;
        pcm[2u * i + 1u] = sample;
    }

    const TrackIntroAnalysis analysis = analyze_intro_pcm(pcm.data(), total_frames, kFs);
    BETTERAM_CHECK(analysis.valid);
    BETTERAM_CHECK_NEAR(analysis.intro_silence_sec, kSilenceSec, 0.03);
    BETTERAM_CHECK(analysis.first_beat_sec >= analysis.intro_silence_sec);
    BETTERAM_CHECK_NEAR(analysis.first_beat_sec, kSilenceSec, 0.04);
    BETTERAM_CHECK_NEAR(analysis.bpm, kTargetBpm, 2.0);
    BETTERAM_CHECK(analysis.bpm_conf > 0.40);
    BETTERAM_CHECK_EQ(analysis.key.camelot_number, 8);
    BETTERAM_CHECK_EQ(analysis.key.camelot_letter, 'A');
    BETTERAM_CHECK(analysis.key.confidence > 0.25f);
    BETTERAM_CHECK(analysis.avg_lufs > -28.0 && analysis.avg_lufs < 0.0);

    // Soft ambient intro pad after silence, with first strong kick delayed by 0.80 s
    const std::size_t pad_frames = static_cast<std::size_t>(std::lround(4.0 * kFs));
    std::vector<float> pad_pcm(pad_frames * 2u, 0.0f);
    for (std::size_t i = 0; i < pad_frames; ++i) {
        const double t = static_cast<double>(i) / kFs;
        if (t < 0.60) continue;
        double s = 0.03 * std::sin(kTwoPi * 440.0 * t); // Quiet pad > -48 dBFS
        if (t >= 1.40) {
            const double bp = std::fmod(t - 1.40, 0.50);
            s += std::exp(-bp * 30.0) * std::sin(kTwoPi * 70.0 * bp) * 0.65;
        }
        pad_pcm[2u * i] = static_cast<float>(s);
        pad_pcm[2u * i + 1u] = static_cast<float>(s);
    }
    const TrackIntroAnalysis pad_res = analyze_intro_pcm(pad_pcm.data(), pad_frames, kFs);
    BETTERAM_CHECK(pad_res.valid);
    BETTERAM_CHECK_NEAR(pad_res.intro_silence_sec, 0.60, 0.03);
    BETTERAM_CHECK_NEAR(pad_res.first_beat_sec, 1.40, 0.05);

    // Edge cases: null/empty input and all-silent buffer (key must report undetermined camelot_number == 0)
    const TrackIntroAnalysis null_res = analyze_intro_pcm(nullptr, 1024, kFs);
    BETTERAM_CHECK(!null_res.valid);
    BETTERAM_CHECK_EQ(null_res.key.camelot_number, 0);

    const TrackIntroAnalysis empty_res = analyze_intro_pcm(pcm.data(), 0, kFs);
    BETTERAM_CHECK(!empty_res.valid);
    BETTERAM_CHECK_EQ(empty_res.key.camelot_number, 0);

    const std::vector<float> silent_pcm(static_cast<std::size_t>(kFs * 2.0) * 2u, 0.0f);
    const TrackIntroAnalysis silent_res = analyze_intro_pcm(silent_pcm.data(), static_cast<std::size_t>(kFs * 2.0), kFs);
    BETTERAM_CHECK(silent_res.valid);
    BETTERAM_CHECK_NEAR(silent_res.intro_silence_sec, 2.0, 0.02);
    BETTERAM_CHECK_NEAR(silent_res.avg_lufs, -70.0, 1e-6);
    BETTERAM_CHECK_NEAR(silent_res.bpm_conf, 0.0, 1e-6);
    BETTERAM_CHECK_EQ(silent_res.key.camelot_number, 0);
    BETTERAM_CHECK_NEAR(silent_res.key.confidence, 0.0, 1e-6);

    // Forwarding an undetermined analysis key into TrackMixProfile must yield Unknown (not false 8A!)
    {
        const TrackMixProfile silent_prof{
            .album = "Unpitched",
            .duration_sec = 180.0,
            .camelot_num = silent_res.key.camelot_number,
            .camelot_letter = silent_res.key.camelot_letter,
            .key_conf = static_cast<double>(silent_res.key.confidence),
        };
        const TrackMixProfile known_prof{
            .album = "Known",
            .duration_sec = 180.0,
            .camelot_num = 8,
            .camelot_letter = 'A',
            .key_conf = 0.85,
        };
        BETTERAM_CHECK_EQ(plan_ios_automix(silent_prof, known_prof).harmonic, HarmonicCompatibility::Unknown);
    }

    // NaN / Inf sample sanitization: corrupted PCM samples must never poison outputs
    {
        std::vector<float> dirty_pcm = pcm;
        dirty_pcm[0] = std::numeric_limits<float>::quiet_NaN();
        dirty_pcm[1] = std::numeric_limits<float>::infinity();
        dirty_pcm[total_frames] = -std::numeric_limits<float>::infinity();
        dirty_pcm[total_frames + 1u] = std::numeric_limits<float>::quiet_NaN();

        const TrackIntroAnalysis dirty_res = analyze_intro_pcm(dirty_pcm.data(), total_frames, kFs);
        BETTERAM_CHECK(dirty_res.valid);
        BETTERAM_CHECK(std::isfinite(dirty_res.bpm));
        BETTERAM_CHECK(std::isfinite(dirty_res.bpm_conf));
        BETTERAM_CHECK(std::isfinite(dirty_res.intro_silence_sec));
        BETTERAM_CHECK(std::isfinite(dirty_res.first_beat_sec));
        BETTERAM_CHECK(std::isfinite(dirty_res.avg_lufs));
        BETTERAM_CHECK(std::isfinite(dirty_res.key.confidence));
        BETTERAM_CHECK_NEAR(dirty_res.intro_silence_sec, kSilenceSec, 0.03);
        BETTERAM_CHECK_NEAR(dirty_res.bpm, kTargetBpm, 2.0);
        BETTERAM_CHECK_EQ(dirty_res.key.camelot_number, 8);
    }

    // 192 kHz Hi-Res sample rate stability & accuracy
    {
        constexpr double kHiFs = 192000.0;
        constexpr double kHiSilence = 0.50;
        constexpr double kHiTotal = 4.50;
        constexpr double kHiBpm = 120.0;
        constexpr double kHiBeatPeriod = 60.0 / kHiBpm;
        const std::size_t hi_frames = static_cast<std::size_t>(std::lround(kHiTotal * kHiFs));
        std::vector<float> hi_pcm(hi_frames * 2u, 0.0f);
        for (std::size_t i = 0; i < hi_frames; ++i) {
            const double t = static_cast<double>(i) / kHiFs;
            if (t < kHiSilence) continue;
            const double at = t - kHiSilence;
            const double bp = std::fmod(at, kHiBeatPeriod);
            const double kick = std::exp(-bp * 28.0) * std::sin(kTwoPi * 72.0 * bp) * 0.55;
            const double triad = 0.20 * std::sin(kTwoPi * 220.0 * at) +
                                 0.18 * std::sin(kTwoPi * 261.63 * at) +
                                 0.18 * std::sin(kTwoPi * 329.63 * at);
            const float s = static_cast<float>(kick + triad);
            hi_pcm[2u * i] = s;
            hi_pcm[2u * i + 1u] = s;
        }
        const TrackIntroAnalysis hi_res = analyze_intro_pcm(hi_pcm.data(), hi_frames, kHiFs);
        BETTERAM_CHECK(hi_res.valid);
        BETTERAM_CHECK(std::isfinite(hi_res.avg_lufs));
        BETTERAM_CHECK_NEAR(hi_res.intro_silence_sec, kHiSilence, 0.03);
        BETTERAM_CHECK_NEAR(hi_res.bpm, kHiBpm, 2.5);
        BETTERAM_CHECK_EQ(hi_res.key.camelot_number, 8);
    }
}

BETTERAM_TEST(ios_automix_planner_same_album_gapless_and_shuffle_unlock) {
    const TrackMixProfile track1{
        .title = "Dawn FM",
        .artist = "The Weeknd",
        .album = "Dawn FM",
        .track_number = 1,
        .genre = "Pop",
        .duration_sec = 96.0,
        .bpm = 120.0,
        .bpm_conf = 0.85,
        .camelot_num = 8,
        .camelot_letter = 'A',
        .key_conf = 0.80,
        .outro_drop_sec = 80.0,
    };
    const TrackMixProfile track2{
        .title = "Gasoline",
        .artist = "The Weeknd",
        .album = "dawn fm", // case-insensitive same album
        .track_number = 2,
        .genre = "Pop",
        .duration_sec = 212.0,
        .bpm = 123.0,
        .bpm_conf = 0.88,
        .camelot_num = 8,
        .camelot_letter = 'A',
        .key_conf = 0.82,
        .intro_silence_sec = 1.5,
    };

    const DualDeckTransitionPlan gapless = plan_ios_automix(track1, track2);
    BETTERAM_CHECK(!gapless.enable_overlap);
    BETTERAM_CHECK_EQ(gapless.archetype, DualDeckArchetype::GaplessAlbumLock);
    BETTERAM_CHECK_NEAR(gapless.advance_time_sec, 0.0, 1e-6);
    BETTERAM_CHECK_NEAR(gapless.track_b_cue_in_sec, 0.0, 1e-6);

    // Non-consecutive tracks from same album (e.g. shuffle mode) still mix!
    TrackMixProfile track5 = track2;
    track5.track_number = 5;
    const DualDeckTransitionPlan shuffled = plan_ios_automix(track1, track5);
    BETTERAM_CHECK(shuffled.enable_overlap);
    BETTERAM_CHECK(shuffled.archetype != DualDeckArchetype::GaplessAlbumLock);
    BETTERAM_CHECK(shuffled.advance_time_sec >= 6.0);
}

BETTERAM_TEST(ios_automix_planner_long_outro_pop_clash_tempo_jump_and_intro_trim) {
    // 1. Compatible BPM + compatible Camelot key + long outro -> 14..22s BeatMatchedClubBlend
    {
        const TrackMixProfile a{
            .title = "One More Time",
            .artist = "Daft Punk",
            .album = "Discovery",
            .track_number = 1,
            .duration_sec = 320.0,
            .bpm = 123.0,
            .bpm_conf = 0.90,
            .camelot_num = 8,
            .camelot_letter = 'A',
            .key_conf = 0.85,
            .outro_drop_sec = 300.0, // 20s outro tail
        };
        const TrackMixProfile b{
            .title = "Music Sounds Better With You",
            .artist = "Stardust",
            .album = "Single",
            .track_number = 1,
            .duration_sec = 260.0,
            .bpm = 125.0,
            .bpm_conf = 0.90,
            .camelot_num = 9,
            .camelot_letter = 'A',
            .key_conf = 0.85,
            .intro_silence_sec = 0.15,
        };
        const DualDeckTransitionPlan p = plan_ios_automix(a, b);
        BETTERAM_CHECK(p.enable_overlap);
        BETTERAM_CHECK_EQ(p.archetype, DualDeckArchetype::BeatMatchedClubBlend);
        BETTERAM_CHECK(p.tempo_compatible);
        BETTERAM_CHECK(p.advance_time_sec >= 14.0 && p.advance_time_sec <= 22.0);
        BETTERAM_CHECK_NEAR(p.tempo_ramp_target_ratio, 125.0 / 123.0, 1e-4);
        BETTERAM_CHECK(p.bass_swap_point >= 0.40 && p.bass_swap_point <= 0.55);
        BETTERAM_CHECK_NEAR(p.track_b_cue_in_sec, 0.0, 1e-6);
    }

    // 2. Half/double-time compatible (70 BPM -> 140 BPM) + relative major/minor (8A -> 8B) + long outro
    {
        const TrackMixProfile a{
            .album = "Album A",
            .track_number = 1,
            .duration_sec = 220.0,
            .bpm = 70.0,
            .bpm_conf = 0.80,
            .camelot_num = 8,
            .camelot_letter = 'A',
            .key_conf = 0.80,
            .outro_drop_sec = 202.0, // 18s outro
        };
        const TrackMixProfile b{
            .album = "Album B",
            .track_number = 2,
            .duration_sec = 210.0,
            .bpm = 140.0,
            .bpm_conf = 0.85,
            .camelot_num = 8,
            .camelot_letter = 'B',
            .key_conf = 0.80,
        };
        const DualDeckTransitionPlan p = plan_ios_automix(a, b);
        BETTERAM_CHECK(p.enable_overlap);
        BETTERAM_CHECK_EQ(p.archetype, DualDeckArchetype::BeatMatchedClubBlend);
        BETTERAM_CHECK(p.tempo_compatible);
        BETTERAM_CHECK_NEAR(p.tempo_ramp_target_ratio, 1.0, 1e-4);
        BETTERAM_CHECK(p.advance_time_sec >= 14.0 && p.advance_time_sec <= 22.0);
        BETTERAM_CHECK(p.bass_swap_point >= 0.40 && p.bass_swap_point <= 0.55);
    }

    // 3. Standard compatible pop/R&B (no long outro) -> 9..14s
    {
        const TrackMixProfile a{
            .album = "Pop A",
            .duration_sec = 200.0,
            .bpm = 118.0,
            .bpm_conf = 0.85,
            .camelot_num = 5,
            .camelot_letter = 'A',
            .key_conf = 0.80,
            .outro_drop_sec = 0.0,
        };
        const TrackMixProfile b{
            .album = "Pop B",
            .duration_sec = 195.0,
            .bpm = 122.0,
            .bpm_conf = 0.85,
            .camelot_num = 5,
            .camelot_letter = 'A',
            .key_conf = 0.80,
        };
        const DualDeckTransitionPlan p = plan_ios_automix(a, b);
        BETTERAM_CHECK(p.enable_overlap);
        BETTERAM_CHECK_EQ(p.archetype, DualDeckArchetype::BeatMatchedClubBlend);
        BETTERAM_CHECK(p.advance_time_sec >= 9.0 && p.advance_time_sec <= 14.0);
        BETTERAM_CHECK(p.bass_swap_point >= 0.40 && p.bass_swap_point <= 0.55);
    }

    // 4. Key clash (8A -> 2B) with compatible tempo -> HarmonicFilterSweep, 6..8.5s
    {
        const TrackMixProfile a{
            .album = "Clash A",
            .duration_sec = 210.0,
            .bpm = 122.0,
            .bpm_conf = 0.85,
            .camelot_num = 8,
            .camelot_letter = 'A',
            .key_conf = 0.85,
            .outro_drop_sec = 192.0,
        };
        const TrackMixProfile b{
            .album = "Clash B",
            .duration_sec = 205.0,
            .bpm = 124.0,
            .bpm_conf = 0.85,
            .camelot_num = 2,
            .camelot_letter = 'B',
            .key_conf = 0.85,
        };
        const DualDeckTransitionPlan p = plan_ios_automix(a, b);
        BETTERAM_CHECK(p.enable_overlap);
        BETTERAM_CHECK_EQ(p.harmonic, HarmonicCompatibility::Clash);
        BETTERAM_CHECK_EQ(p.archetype, DualDeckArchetype::HarmonicFilterSweep);
        BETTERAM_CHECK(p.advance_time_sec >= 6.0 && p.advance_time_sec <= 8.5);
        BETTERAM_CHECK(p.bass_swap_point >= 0.40 && p.bass_swap_point <= 0.55);
    }

    // 5. Large tempo jump (>16%: 90 BPM -> 128 BPM) -> EchoWashDropIn, 6..8.5s, ratio == 1.0
    {
        const TrackMixProfile a{
            .album = "Slow A",
            .duration_sec = 210.0,
            .bpm = 90.0,
            .bpm_conf = 0.85,
            .camelot_num = 8,
            .camelot_letter = 'A',
            .key_conf = 0.80,
        };
        const TrackMixProfile b{
            .album = "Fast B",
            .duration_sec = 210.0,
            .bpm = 128.0,
            .bpm_conf = 0.85,
            .camelot_num = 8,
            .camelot_letter = 'A',
            .key_conf = 0.80,
        };
        const DualDeckTransitionPlan p = plan_ios_automix(a, b);
        BETTERAM_CHECK(p.enable_overlap);
        BETTERAM_CHECK_EQ(p.archetype, DualDeckArchetype::EchoWashDropIn);
        BETTERAM_CHECK(!p.tempo_compatible);
        BETTERAM_CHECK(p.advance_time_sec >= 6.0 && p.advance_time_sec <= 8.5);
        BETTERAM_CHECK_NEAR(p.tempo_ramp_target_ratio, 1.0, 1e-6);
        BETTERAM_CHECK(p.bass_swap_point >= 0.40 && p.bass_swap_point <= 0.55);
    }

    // 6. Intro silence trimming (>0.35s trimmed cleanly, clamped <= 8.0s) & ±8% organic tempo clamp
    {
        const TrackMixProfile a{
            .album = "Trim A",
            .duration_sec = 220.0,
            .bpm = 120.0,
            .bpm_conf = 0.85,
            .camelot_num = 8,
            .camelot_letter = 'A',
            .key_conf = 0.80,
        };
        TrackMixProfile b{
            .album = "Trim B",
            .duration_sec = 240.0,
            .bpm = 134.0, // +11.67% -> within 14% compatible, ratio clamped to +8% = 1.08
            .bpm_conf = 0.85,
            .camelot_num = 8,
            .camelot_letter = 'A',
            .key_conf = 0.80,
            .intro_silence_sec = 2.40,
        };
        const DualDeckTransitionPlan p_trim = plan_ios_automix(a, b);
        BETTERAM_CHECK(p_trim.track_b_cue_in_sec > 2.0 && p_trim.track_b_cue_in_sec < 2.40);
        BETTERAM_CHECK_NEAR(p_trim.tempo_ramp_target_ratio, 1.08, 1e-6);

        b.intro_silence_sec = 14.0;
        const DualDeckTransitionPlan p_clamped = plan_ios_automix(a, b);
        BETTERAM_CHECK_NEAR(p_clamped.track_b_cue_in_sec, 8.0, 1e-6);

        b.intro_silence_sec = 0.30;
        const DualDeckTransitionPlan p_notrim = plan_ios_automix(a, b);
        BETTERAM_CHECK_NEAR(p_notrim.track_b_cue_in_sec, 0.0, 1e-6);
    }
}

BETTERAM_TEST(ios_automix_planner_6_archetypes_key_lock_and_same_album_option) {
    // 1. skip_same_album option: same album with track_number=0 locks when true, mixes when false!
    {
        const TrackMixProfile a{.title = "Song 1", .album = "Random Access Memories", .duration_sec = 220.0, .bpm = 120.0};
        const TrackMixProfile b{.title = "Song 2", .album = "random access memories", .duration_sec = 220.0, .bpm = 120.0};

        AutoMixPlannerOptions opt_skip{};
        opt_skip.skip_same_album = true;
        const auto locked = plan_ios_automix(a, b, DualDeckStyle::SmartAuto, opt_skip);
        BETTERAM_CHECK(!locked.enable_overlap);
        BETTERAM_CHECK_EQ(locked.archetype, DualDeckArchetype::GaplessAlbumLock);
        BETTERAM_CHECK_EQ(locked.tap_archetype, TapTransitionArchetype::PassThrough);

        AutoMixPlannerOptions opt_mix{};
        opt_mix.skip_same_album = false;
        const auto unlocked = plan_ios_automix(a, b, DualDeckStyle::SmartAuto, opt_mix);
        BETTERAM_CHECK(unlocked.enable_overlap);
        BETTERAM_CHECK(unlocked.archetype != DualDeckArchetype::GaplessAlbumLock);
    }

    // 2. Harmonic Key-Lock: 1-semitone clash (8A -> 3A = +1 semitone, 8A -> 1A = -1 semitone)
    {
        const TrackMixProfile a{
            .album = "KeyA", .duration_sec = 210.0, .bpm = 124.0, .bpm_conf = 0.9,
            .camelot_num = 8, .camelot_letter = 'A', .key_conf = 0.85, .outro_drop_sec = 195.0,
        };
        const TrackMixProfile b_up{
            .album = "KeyBUp", .duration_sec = 210.0, .bpm = 125.0, .bpm_conf = 0.9,
            .camelot_num = 3, .camelot_letter = 'A', .key_conf = 0.85,
        };
        const TrackMixProfile b_down{
            .album = "KeyBDown", .duration_sec = 210.0, .bpm = 125.0, .bpm_conf = 0.9,
            .camelot_num = 1, .camelot_letter = 'A', .key_conf = 0.85,
        };

        const auto p_up = plan_ios_automix(a, b_up);
        BETTERAM_CHECK_NEAR(p_up.semitone_nudge, 1.0, 1e-6);
        BETTERAM_CHECK_EQ(p_up.tap_archetype, TapTransitionArchetype::BeatmatchBassSwap);
        BETTERAM_CHECK_NEAR(p_up.beat_period_sec, 60.0 / 124.0, 1e-4);

        const auto p_down = plan_ios_automix(a, b_down);
        BETTERAM_CHECK_NEAR(p_down.semitone_nudge, -1.0, 1e-6);
        BETTERAM_CHECK_EQ(p_down.tap_archetype, TapTransitionArchetype::BeatmatchBassSwap);

        // Disabling harmonic_key_lock keeps semitone_nudge == 0 and falls back to CrossoverSweep on clash!
        AutoMixPlannerOptions no_lock{};
        no_lock.harmonic_key_lock = false;
        const auto p_nolock = plan_ios_automix(a, b_up, DualDeckStyle::SmartAuto, no_lock);
        BETTERAM_CHECK_NEAR(p_nolock.semitone_nudge, 0.0, 1e-6);
        BETTERAM_CHECK_EQ(p_nolock.tap_archetype, TapTransitionArchetype::CrossoverSweep);
    }

    // 3. SoftJoinBloom on large loudness jump (>= 6 dB)
    {
        const TrackMixProfile a{
            .album = "QuietA", .duration_sec = 200.0, .bpm = 110.0, .avg_lufs = -16.0, .outro_lufs = -21.0,
        };
        const TrackMixProfile b{
            .album = "LoudB", .duration_sec = 200.0, .bpm = 112.0, .avg_lufs = -9.0, .intro_lufs = -8.5,
        };
        const auto p = plan_ios_automix(a, b);
        BETTERAM_CHECK(p.enable_overlap);
        BETTERAM_CHECK_EQ(p.archetype, DualDeckArchetype::SoftJoinBloom);
        BETTERAM_CHECK_EQ(p.tap_archetype, TapTransitionArchetype::SoftJoinBloom);
        BETTERAM_CHECK_NEAR(p.loudness_jump_db, 12.5, 1e-6);
    }

    // 4. LoopRollDrop on clean instrumental high-energy buildup outro
    {
        const TrackMixProfile a{
            .album = "ClubA", .duration_sec = 210.0, .bpm = 126.0, .bpm_conf = 0.9,
            .camelot_num = 8, .camelot_letter = 'A', .key_conf = 0.85,
            .outro_drop_sec = 200.0, // 10s buildup
            .avg_lufs = -12.0, .outro_lufs = -12.0, .outro_vocal_presence = 0.15,
        };
        const TrackMixProfile b{
            .album = "ClubB", .duration_sec = 210.0, .bpm = 128.0, .bpm_conf = 0.9,
            .camelot_num = 8, .camelot_letter = 'A', .key_conf = 0.85,
            .avg_lufs = -9.5, .intro_lufs = -9.5,
        };
        const auto p = plan_ios_automix(a, b);
        BETTERAM_CHECK(p.enable_overlap);
        BETTERAM_CHECK_EQ(p.archetype, DualDeckArchetype::LoopRollDrop);
        BETTERAM_CHECK_EQ(p.tap_archetype, TapTransitionArchetype::LoopRollDrop);
    }

    // 5. RhythmicStabTease on upbeat close-BPM harmonic pair with crisp first beat
    {
        const TrackMixProfile a{
            .album = "HouseA", .duration_sec = 210.0, .bpm = 124.0, .bpm_conf = 0.9,
            .camelot_num = 6, .camelot_letter = 'A', .key_conf = 0.85,
        };
        const TrackMixProfile b{
            .album = "HouseB", .duration_sec = 210.0, .bpm = 126.0, .bpm_conf = 0.9,
            .camelot_num = 6, .camelot_letter = 'A', .key_conf = 0.85,
            .first_beat_sec = 0.25,
        };
        const auto p = plan_ios_automix(a, b);
        BETTERAM_CHECK(p.enable_overlap);
        BETTERAM_CHECK_EQ(p.archetype, DualDeckArchetype::RhythmicStabTease);
        BETTERAM_CHECK_EQ(p.tap_archetype, TapTransitionArchetype::RhythmicStabTease);
    }

    // 6. Explicit user styles map deterministically to all expected TapTransitionArchetypes
    {
        const TrackMixProfile a{.album = "StyleA", .duration_sec = 200.0, .bpm = 122.0};
        const TrackMixProfile b{.album = "StyleB", .duration_sec = 200.0, .bpm = 124.0};
        BETTERAM_CHECK_EQ(plan_ios_automix(a, b, DualDeckStyle::ClubBeatmatch).tap_archetype, TapTransitionArchetype::BeatmatchBassSwap);
        BETTERAM_CHECK_EQ(plan_ios_automix(a, b, DualDeckStyle::EchoThrow).tap_archetype, TapTransitionArchetype::EchoOutThrow);
        BETTERAM_CHECK_EQ(plan_ios_automix(a, b, DualDeckStyle::CrossoverSweep).tap_archetype, TapTransitionArchetype::CrossoverSweep);
        BETTERAM_CHECK_EQ(plan_ios_automix(a, b, DualDeckStyle::LoopDrop).tap_archetype, TapTransitionArchetype::LoopRollDrop);
        BETTERAM_CHECK_EQ(plan_ios_automix(a, b, DualDeckStyle::SmoothCrossfade).tap_archetype, TapTransitionArchetype::SoftJoinBloom);
    }
}

BETTERAM_TEST(smart_outro_detector_battles_long_outros_without_false_triggers) {
    using namespace betteram::runtime;

    auto make_body = [](SmartOutroDetector& det, double dur_sec) {
        det.reset();
        for (int i = 0; i < 40; ++i) {
            SmartOutroSample s{};
            s.cur_sec = 20.0 + i * 2.0;
            s.dur_sec = dur_sec;
            s.momentary_lufs = -10.0;
            s.short_rms = 0.25;
            s.rolling_rms = 0.25;
            s.vocal_activity = 0.60;
            s.dt_sec = 0.1;
            const auto d = det.update(s);
            BETTERAM_CHECK(!d.trigger);
        }
    };

    // 1. Mid-song quiet bridge (at 45% of song) MUST NEVER trigger!
    {
        SmartOutroDetector det;
        make_body(det, 240.0);
        for (int i = 0; i < 80; ++i) {
            SmartOutroSample s{};
            s.cur_sec = 105.0 + i * 0.1;
            s.dur_sec = 240.0;
            s.momentary_lufs = -45.0;
            s.short_rms = 0.001;
            s.rolling_rms = 0.05;
            s.vocal_activity = 0.0;
            s.dt_sec = 0.1;
            BETTERAM_CHECK(!det.update(s).trigger);
        }
    }

    // 2. Brief 2.0s drum break in final 30% MUST NOT trigger when full beat returns!
    {
        SmartOutroDetector det;
        make_body(det, 240.0);
        for (int i = 0; i < 20; ++i) {
            SmartOutroSample s{};
            s.cur_sec = 180.0 + i * 0.1;
            s.dur_sec = 240.0;
            s.momentary_lufs = -22.0;
            s.short_rms = 0.08;
            s.rolling_rms = 0.20;
            s.vocal_activity = 0.05;
            s.dt_sec = 0.1;
            BETTERAM_CHECK(!det.update(s).trigger);
        }
        SmartOutroSample loud{};
        loud.cur_sec = 182.5;
        loud.dur_sec = 240.0;
        loud.momentary_lufs = -10.0;
        loud.short_rms = 0.25;
        loud.rolling_rms = 0.24;
        loud.vocal_activity = 0.70;
        loud.dt_sec = 0.1;
        BETTERAM_CHECK(!det.update(loud).trigger);
        BETTERAM_CHECK_NEAR(det.fade_hold_sec, 0.0, 1e-6);
    }

    // 3. Dead/silent 40-second outro tail triggers cleanly after 1.5s with force_soft_bloom=true
    {
        SmartOutroDetector det;
        make_body(det, 240.0);
        SmartOutroDecision fired{};
        for (int i = 0; i < 25; ++i) {
            SmartOutroSample s{};
            s.cur_sec = 195.0 + i * 0.1;
            s.dur_sec = 240.0;
            s.momentary_lufs = -44.0;
            s.short_rms = 0.002;
            s.rolling_rms = 0.10;
            s.vocal_activity = 0.0;
            s.dt_sec = 0.1;
            fired = det.update(s);
            if (fired.trigger) break;
        }
        BETTERAM_CHECK(fired.trigger);
        BETTERAM_CHECK_EQ(fired.reason, SmartOutroReason::DeadSilentTail);
        BETTERAM_CHECK(fired.force_soft_bloom);
    }

    // 4. Long quiet fading non-vocal outro (-9.5 dB vs body) triggers after 3.2s
    {
        SmartOutroDetector det;
        make_body(det, 240.0);
        SmartOutroDecision fired{};
        for (int i = 0; i < 45; ++i) {
            SmartOutroSample s{};
            s.cur_sec = 185.0 + i * 0.1;
            s.dur_sec = 240.0;
            s.momentary_lufs = -19.5;
            s.short_rms = 0.09;
            s.rolling_rms = 0.18;
            s.vocal_activity = 0.10;
            s.dt_sec = 0.1;
            fired = det.update(s);
            if (fired.trigger) break;
        }
        BETTERAM_CHECK(fired.trigger);
        BETTERAM_CHECK_EQ(fired.reason, SmartOutroReason::QuietFadingOutro);
    }

    // 5. Long repetitive instrumental outro (240s song, 44s left, no vocals, lower energy) triggers after 5.5s
    {
        SmartOutroDetector det;
        make_body(det, 240.0);
        SmartOutroDecision fired{};
        for (int i = 0; i < 70; ++i) {
            SmartOutroSample s{};
            s.cur_sec = 196.0 + i * 0.1;
            s.dur_sec = 240.0;
            s.momentary_lufs = -14.5;
            s.short_rms = 0.16;
            s.rolling_rms = 0.22;
            s.vocal_activity = 0.08;
            s.dt_sec = 0.1;
            fired = det.update(s);
            if (fired.trigger) break;
        }
        BETTERAM_CHECK(fired.trigger);
        BETTERAM_CHECK_EQ(fired.reason, SmartOutroReason::LongInstrumentalOutro);
    }

    // 6. Remembered SQLite outro point triggers immediately at cached_outro_drop_sec, never when gapless_protected
    {
        SmartOutroDetector det;
        make_body(det, 240.0);
        SmartOutroSample s{};
        s.cur_sec = 192.0;
        s.dur_sec = 240.0;
        s.cached_outro_drop_sec = 191.5;
        s.gapless_protected = true;
        BETTERAM_CHECK(!det.update(s).trigger);

        s.gapless_protected = false;
        const auto fired = det.update(s);
        BETTERAM_CHECK(fired.trigger);
        BETTERAM_CHECK_EQ(fired.reason, SmartOutroReason::CachedOutroPoint);
    }
}

BETTERAM_TEST(apple_soundcheck_itunnorm_parser_and_atmos_trim) {
    using namespace betteram::runtime;

    // 1. Official Apple iTunNORM SoundCheck vectors:
    //    0x000003E8 = 1000 -> -16.0 LUFS exactly
    BETTERAM_CHECK_NEAR(parse_itunnorm_soundcheck_lufs(" 000003E8 000003E8 000009C4 000009C4"), -16.0, 0.05);
    //    0x00000FA0 = 4000 -> -16 + 10*log10(4) = -9.98 LUFS (loud modern pop stereo)
    BETTERAM_CHECK_NEAR(parse_itunnorm_soundcheck_lufs("00000FA0 00000D00 00002710 00002710"), -9.98, 0.10);
    //    0x00000277 = 631 -> -16 + 10*log10(0.631) = -18.0 LUFS (Dolby Atmos master)
    BETTERAM_CHECK_NEAR(parse_itunnorm_soundcheck_lufs("00000277 00000277"), -18.0, 0.10);
    //    Invalid / empty -> -70.0 sentinel
    BETTERAM_CHECK(parse_itunnorm_soundcheck_lufs("") <= -65.0);
    BETTERAM_CHECK(parse_itunnorm_soundcheck_lufs("not-hex") <= -65.0);

    // 2. Atmos (-18 LUFS) -> Stereo (-10 LUFS): attenuate B entry cleanly (~ -5.8 dB)
    const float atmos_to_stereo = compute_atmos_transition_trim_db(true, false, -18.0, -10.0);
    BETTERAM_CHECK(atmos_to_stereo < -4.5f && atmos_to_stereo > -7.0f);

    // 3. Stereo (-10 LUFS) -> Atmos (-18 LUFS): lift Atmos entry smoothly (~ +5.8 dB)
    const float stereo_to_atmos = compute_atmos_transition_trim_db(false, true, -10.0, -18.0);
    BETTERAM_CHECK(stereo_to_atmos > 4.5f && stereo_to_atmos <= 6.0f);

    // 4. Fallback when SoundCheck missing on Atmos -> Stereo still protects listener (-4.3 dB)
    const float fallback_trim = compute_atmos_transition_trim_db(true, false, -70.0, -70.0);
    BETTERAM_CHECK(fallback_trim < -3.0f && fallback_trim > -5.5f);

    // 5. Same-format well-matched pair -> 0.0 dB (zero unnecessary gain change)
    BETTERAM_CHECK_NEAR(compute_atmos_transition_trim_db(false, false, -11.0, -12.0), 0.0f, 1e-4f);
}

int main() {
    return betteram::test::run_all("betteram_test_ios_automix_planner");
}
