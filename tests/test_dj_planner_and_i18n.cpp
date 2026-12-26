#include "betteram/core/i18n.hpp"
#include "betteram/core/smart_dj_planner.hpp"
#include "test_framework.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

using namespace betteram::core;

namespace {

double compute_sequence_avg_score(
    const std::vector<AnalyzedTrackEntry>& seq,
    DjSetCurve curve) {
    if (seq.size() < 2u) {
        return 1.0;
    }
    auto target_e = [curve](std::size_t pos, std::size_t count) -> double {
        const double u = static_cast<double>(pos) / static_cast<double>(count - 1u);
        switch (curve) {
            case DjSetCurve::WarmUpBuild:
                return 0.25 + 0.65 * u;
            case DjSetCurve::PeakTimeClub:
                return 0.65 + 0.30 * std::sin(3.14159265358979323846 * std::pow(u, 0.85));
            case DjSetCurve::ChillWindDown:
                return 0.80 - 0.60 * u;
        }
        return 0.5;
    };

    double sum = 0.0;
    for (std::size_t i = 0u; i + 1u < seq.size(); ++i) {
        const double td = target_e(i + 1u, seq.size()) - target_e(i, seq.size());
        sum += dj_transition_score(seq[i], seq[i + 1u], td);
    }
    return sum / static_cast<double>(seq.size() - 1u);
}

std::vector<AnalyzedTrackEntry> make_shuffled_dj_pool() {
    // Deliberately jumbled order with harmonic clashes, alternating tempos, and erratic energy.
    return {
        AnalyzedTrackEntry{"t01", "Peak Drop",     "Artist A", "Club LP",   128.0, "10A", 0.92, -8.0,  245.0},
        AnalyzedTrackEntry{"t02", "Warm Opener",   "Artist B", "Intro EP",  118.0, "8A",  0.24, -14.0, 210.0},
        AnalyzedTrackEntry{"t03", "Midnight Peak", "Artist C", "Club LP",   127.0, "11A", 0.88, -8.5,  260.0},
        AnalyzedTrackEntry{"t04", "Sunset Glide",  "Artist D", "Chill Vol", 119.0, "8B",  0.34, -13.2, 230.0},
        AnalyzedTrackEntry{"t05", "Warehouse",     "Artist E", "Rave EP",   129.0, "10B", 0.95, -7.8,  255.0},
        AnalyzedTrackEntry{"t06", "Velvet Lounge", "Artist F", "Chill Vol", 117.0, "7A",  0.20, -14.5, 225.0},
        AnalyzedTrackEntry{"t07", "Groove Lift",   "Artist G", "House LP",  123.0, "9A",  0.60, -10.5, 240.0},
        AnalyzedTrackEntry{"t08", "Deep Pulse",    "Artist H", "House LP",  121.0, "9B",  0.48, -11.5, 235.0},
        AnalyzedTrackEntry{"t09", "Laser Synth",   "Artist I", "Rave EP",   126.0, "11B", 0.80, -9.0,  250.0},
        AnalyzedTrackEntry{"t10", "Rising Tide",   "Artist J", "House LP",  124.5, "10A", 0.72, -9.8,  238.0},
    };
}

} // namespace

BETTERAM_TEST(camelot_parsing_and_compatibility_scoring) {
    // Direct Camelot notation
    const CamelotCode c8a = parse_camelot_key("8A");
    BETTERAM_CHECK(c8a.valid());
    BETTERAM_CHECK_EQ(c8a.number, 8);
    BETTERAM_CHECK_EQ(c8a.letter, 'A');
    BETTERAM_CHECK_EQ(c8a.to_string(), std::string("8A"));

    const CamelotCode c12b = parse_camelot_key("  12b (E) ");
    BETTERAM_CHECK(c12b.valid());
    BETTERAM_CHECK_EQ(c12b.number, 12);
    BETTERAM_CHECK_EQ(c12b.letter, 'B');

    // Musical keys -> Camelot (all key families & enharmonics)
    BETTERAM_CHECK_EQ(parse_camelot_key("A minor"), (CamelotCode{8, 'A'}));
    BETTERAM_CHECK_EQ(parse_camelot_key("Am"), (CamelotCode{8, 'A'}));
    BETTERAM_CHECK_EQ(parse_camelot_key("C major"), (CamelotCode{8, 'B'}));
    BETTERAM_CHECK_EQ(parse_camelot_key("C"), (CamelotCode{8, 'B'}));
    BETTERAM_CHECK_EQ(parse_camelot_key("F#m"), (CamelotCode{11, 'A'}));
    BETTERAM_CHECK_EQ(parse_camelot_key("F# minor"), (CamelotCode{11, 'A'}));
    BETTERAM_CHECK_EQ(parse_camelot_key("Gb min"), (CamelotCode{11, 'A'}));
    BETTERAM_CHECK_EQ(parse_camelot_key("Db"), (CamelotCode{3, 'B'}));
    BETTERAM_CHECK_EQ(parse_camelot_key("C# major"), (CamelotCode{3, 'B'}));
    BETTERAM_CHECK_EQ(parse_camelot_key("G#m"), (CamelotCode{1, 'A'}));
    BETTERAM_CHECK_EQ(parse_camelot_key("Abm"), (CamelotCode{1, 'A'}));
    BETTERAM_CHECK_EQ(parse_camelot_key("B major"), (CamelotCode{1, 'B'}));
    BETTERAM_CHECK_EQ(parse_camelot_key("Bb"), (CamelotCode{6, 'B'}));
    BETTERAM_CHECK_EQ(parse_camelot_key("Bbm"), (CamelotCode{3, 'A'}));
    BETTERAM_CHECK_EQ(parse_camelot_key("Em"), (CamelotCode{9, 'A'}));
    BETTERAM_CHECK_EQ(parse_camelot_key("F♯m"), (CamelotCode{11, 'A'}));
    BETTERAM_CHECK_EQ(parse_camelot_key("E♭ major"), (CamelotCode{5, 'B'}));

    // Invalid inputs
    BETTERAM_CHECK(!parse_camelot_key("").valid());
    BETTERAM_CHECK(!parse_camelot_key("13A").valid());
    BETTERAM_CHECK(!parse_camelot_key("0B").valid());
    BETTERAM_CHECK(!parse_camelot_key("8C").valid());
    BETTERAM_CHECK(!parse_camelot_key("H major").valid());
    BETTERAM_CHECK(!parse_camelot_key("not a key").valid());

    // Camelot compatibility hierarchy
    BETTERAM_CHECK_NEAR(camelot_compatibility_score({8, 'A'}, {8, 'A'}), 1.00, 1e-6);
    BETTERAM_CHECK_NEAR(camelot_compatibility_score({8, 'A'}, {9, 'A'}), 0.92, 1e-6);
    BETTERAM_CHECK_NEAR(camelot_compatibility_score({8, 'A'}, {7, 'A'}), 0.92, 1e-6);
    BETTERAM_CHECK_NEAR(camelot_compatibility_score({12, 'A'}, {1, 'A'}), 0.92, 1e-6);
    BETTERAM_CHECK_NEAR(camelot_compatibility_score({8, 'A'}, {8, 'B'}), 0.92, 1e-6);
    BETTERAM_CHECK_NEAR(camelot_compatibility_score({8, 'A'}, {10, 'A'}), 0.78, 1e-6);
    BETTERAM_CHECK_NEAR(camelot_compatibility_score({8, 'A'}, {3, 'A'}), 0.78, 1e-6);
    BETTERAM_CHECK_NEAR(camelot_compatibility_score({8, 'A'}, {9, 'B'}), 0.50, 1e-6);
    BETTERAM_CHECK(camelot_compatibility_score({8, 'A'}, {2, 'A'}) < 0.30);
    BETTERAM_CHECK(camelot_compatibility_score({8, 'A'}, {2, 'B'}) < 0.30);

    // Half/double-time tempo compatibility in dj_transition_score
    const AnalyzedTrackEntry t_70{"a", "Half", "DJ", "Alb", 70.0, "8A", 0.6, -10.0, 200.0};
    const AnalyzedTrackEntry t_140{"b", "Double", "DJ", "Alb", 140.0, "8A", 0.6, -10.0, 200.0};
    const AnalyzedTrackEntry t_105{"c", "Clash", "DJ", "Alb", 105.0, "8A", 0.6, -10.0, 200.0};
    BETTERAM_CHECK(dj_transition_score(t_70, t_140) > 0.95);
    BETTERAM_CHECK(dj_transition_score(t_70, t_140) > dj_transition_score(t_70, t_105) + 0.25);
}

BETTERAM_TEST(optimal_dj_set_builder_and_best_next_tracks) {
    const auto pool = make_shuffled_dj_pool();

    const std::array<DjSetCurve, 3> curves = {
        DjSetCurve::WarmUpBuild,
        DjSetCurve::PeakTimeClub,
        DjSetCurve::ChillWindDown,
    };

    for (DjSetCurve curve : curves) {
        const double shuffled_avg = compute_sequence_avg_score(pool, curve);
        const DjSetOrderResult res = build_optimal_dj_set(pool, curve);

        BETTERAM_CHECK_EQ(res.ordered_tracks.size(), pool.size());
        BETTERAM_CHECK_EQ(res.pair_scores.size(), pool.size() - 1u);
        BETTERAM_CHECK(res.avg_compatibility_score > shuffled_avg);
        BETTERAM_CHECK(res.avg_bpm_jump >= 0.0);

        // Ensure permutation integrity (every track_id present once).
        std::set<std::string> ids;
        for (const auto& t : res.ordered_tracks) {
            ids.insert(t.track_id);
        }
        BETTERAM_CHECK_EQ(ids.size(), pool.size());
    }

    // Verify energy curve shaping on WarmUpBuild vs ChillWindDown
    const DjSetOrderResult warmup = build_optimal_dj_set(pool, DjSetCurve::WarmUpBuild);
    const DjSetOrderResult chill = build_optimal_dj_set(pool, DjSetCurve::ChillWindDown);
    BETTERAM_CHECK(warmup.ordered_tracks.back().energy > warmup.ordered_tracks.front().energy);
    BETTERAM_CHECK(chill.ordered_tracks.front().energy > chill.ordered_tracks.back().energy);

    // Seed track pinning
    const DjSetOrderResult seeded = build_optimal_dj_set(pool, DjSetCurve::PeakTimeClub, "t07");
    BETTERAM_CHECK_EQ(seeded.ordered_tracks.size(), pool.size());
    BETTERAM_CHECK_EQ(seeded.ordered_tracks.front().track_id, std::string("t07"));

    // find_best_next_tracks ranks harmonic + BPM match ahead of clashing tracks
    const AnalyzedTrackEntry now_playing{
        "now", "Now Playing", "Daft Punk", "Discovery", 124.0, "8A", 0.65, -10.0, 240.0};
    const std::vector<AnalyzedTrackEntry> candidates = {
        now_playing, // Must be excluded
        AnalyzedTrackEntry{"bad",   "Clash Track",   "X", "A", 92.0,  "2B", 0.20, -18.0, 200.0},
        AnalyzedTrackEntry{"great", "Perfect Match", "Y", "B", 124.5, "9A", 0.66, -10.2, 210.0},
        AnalyzedTrackEntry{"good",  "Relative Key",  "Z", "C", 126.0, "8B", 0.62, -10.5, 220.0},
    };
    const auto ranked = find_best_next_tracks(now_playing, candidates, 2u);
    BETTERAM_CHECK_EQ(ranked.size(), 2u);
    BETTERAM_CHECK_EQ(ranked[0].first.track_id, std::string("great"));
    BETTERAM_CHECK_EQ(ranked[1].first.track_id, std::string("good"));
    BETTERAM_CHECK(ranked[0].second >= ranked[1].second);
}

BETTERAM_TEST(exporters_m3u8_csv_json_and_track_memory_persistence) {
    const std::vector<AnalyzedTrackEntry> set_tracks = {
        AnalyzedTrackEntry{"trk-1", "One More Time, Live", "Daft Punk", "Alive \"2007\"", 123.0, "10B", 0.85, -9.5, 320.4},
        AnalyzedTrackEntry{"trk-2", "Genesis", "Justice", "Cross", 117.0, "11A", 0.78, -8.2, 234.0},
    };

    // M3U8 export
    const std::string m3u8 = export_dj_set_m3u8(set_tracks, "Friday Club Set");
    BETTERAM_CHECK(m3u8.find("#EXTM3U\n") == 0u);
    BETTERAM_CHECK(m3u8.find("#PLAYLIST:Friday Club Set\n") != std::string::npos);
    BETTERAM_CHECK(m3u8.find("#EXTINF:320,Daft Punk - One More Time, Live\n") != std::string::npos);
    BETTERAM_CHECK(m3u8.find("#EXTBETTERAM:bpm=123.0,key=10B") != std::string::npos);
    BETTERAM_CHECK(m3u8.find("trk-1\n") != std::string::npos);

    // CSV export (verifies RFC 4180 escaping of comma & quotes)
    const std::string csv = export_dj_set_csv(set_tracks);
    BETTERAM_CHECK(csv.find("position,track_id,title,artist,album,bpm,camelot_key,energy,loudness_lufs,duration_sec\n") == 0u);
    BETTERAM_CHECK(csv.find("\"One More Time, Live\"") != std::string::npos);
    BETTERAM_CHECK(csv.find("\"Alive \"\"2007\"\"\"") != std::string::npos);

    // JSON export
    const std::string js = export_dj_set_json(set_tracks, "Friday Club Set");
    const auto parsed = nlohmann::json::parse(js, nullptr, false);
    BETTERAM_CHECK(!parsed.is_discarded());
    BETTERAM_CHECK_EQ(parsed.at("set_title").get<std::string>(), std::string("Friday Club Set"));
    BETTERAM_CHECK_EQ(parsed.at("track_count").get<std::size_t>(), 2u);
    BETTERAM_CHECK_NEAR(parsed.at("avg_bpm").get<double>(), 120.0, 1e-6);
    BETTERAM_CHECK_EQ(parsed.at("tracks").size(), 2u);

    // Atomic file export + TrackMemoryStore persistence in isolated temp dir
    const std::filesystem::path test_dir =
        std::filesystem::temp_directory_path() / "betteram_test_dj_planner_store";
    std::error_code ec;
    std::filesystem::remove_all(test_dir, ec);

    const std::filesystem::path export_path = test_dir / "exports" / "friday.m3u8";
    std::string write_err;
    BETTERAM_CHECK(write_export_file(export_path, m3u8, &write_err));
    BETTERAM_CHECK(std::filesystem::exists(export_path, ec));

    // Overwrite atomically
    BETTERAM_CHECK(write_export_file(export_path, csv, &write_err));
    {
        std::ifstream ifs(export_path, std::ios::binary);
        std::string read_back((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        BETTERAM_CHECK_EQ(read_back, csv);
    }

    const std::filesystem::path mem_path = test_dir / "track_memory.json";
    const std::filesystem::path lib_path = test_dir / "analyzed_library.json";
    const std::string key = TrackMemoryStore::make_track_key("  Instant   Crush ", "DAFT PUNK");
    BETTERAM_CHECK_EQ(key, std::string("instant crush|daft punk"));

    {
        TrackMemoryStore store(mem_path, lib_path);
        BETTERAM_CHECK(store.load(&write_err));

        // Add cues out of order -> sorted chronologically
        BETTERAM_CHECK(store.add_cue(key, "Instant Crush", "Daft Punk", "Drop", 92.5));
        BETTERAM_CHECK(store.add_cue(key, "Instant Crush", "Daft Punk", "Intro", 12.0));
        BETTERAM_CHECK(store.add_cue(key, "Instant Crush", "Daft Punk", "Outro", 280.0));
        BETTERAM_CHECK(store.remove_cue(key, 1u)); // removes "Drop" at index 1

        BETTERAM_CHECK(store.set_ab_loop(key, "Instant Crush", "Daft Punk", SavedAbLoop{
            .a_sec = 64.0,
            .b_sec = 32.0, // Reversed on purpose -> should auto-swap to [32, 64]
            .enabled = true,
            .label = "Chorus Loop",
        }));

        BETTERAM_CHECK(store.set_dsp_override(key, "Instant Crush", "Daft Punk", TrackDspOverride{
            .has_override = true,
            .speed_ratio = 1.04f,
            .bass_boost_db = 3.5f,
            .eq_preset_id = "club-warm",
        }));

        BETTERAM_CHECK(store.upsert_analyzed_track(set_tracks[0]));
        BETTERAM_CHECK(store.upsert_analyzed_track(set_tracks[1]));
        BETTERAM_CHECK(store.save(&write_err));
    }

    {
        TrackMemoryStore reloaded(mem_path, lib_path);
        BETTERAM_CHECK(reloaded.load(&write_err));

        const auto rec_opt = reloaded.get_record(key);
        BETTERAM_CHECK(rec_opt.has_value());
        BETTERAM_CHECK_EQ(rec_opt->cues.size(), 2u);
        BETTERAM_CHECK_EQ(rec_opt->cues[0].label, std::string("Intro"));
        BETTERAM_CHECK_NEAR(rec_opt->cues[0].time_sec, 12.0, 1e-6);
        BETTERAM_CHECK_EQ(rec_opt->cues[1].label, std::string("Outro"));
        BETTERAM_CHECK_NEAR(rec_opt->cues[1].time_sec, 280.0, 1e-6);

        BETTERAM_CHECK(rec_opt->ab_loop.enabled);
        BETTERAM_CHECK_NEAR(rec_opt->ab_loop.a_sec, 32.0, 1e-6);
        BETTERAM_CHECK_NEAR(rec_opt->ab_loop.b_sec, 64.0, 1e-6);
        BETTERAM_CHECK_EQ(rec_opt->ab_loop.label, std::string("Chorus Loop"));

        BETTERAM_CHECK(rec_opt->dsp_override.has_override);
        BETTERAM_CHECK_NEAR(rec_opt->dsp_override.speed_ratio, 1.04f, 1e-5);
        BETTERAM_CHECK_NEAR(rec_opt->dsp_override.bass_boost_db, 3.5f, 1e-5);
        BETTERAM_CHECK_EQ(rec_opt->dsp_override.eq_preset_id, std::string("club-warm"));

        BETTERAM_CHECK_EQ(reloaded.list_all_records().size(), 1u);
        const auto analyzed = reloaded.list_analyzed_tracks();
        BETTERAM_CHECK_EQ(analyzed.size(), 2u);
        BETTERAM_CHECK_EQ(analyzed[0].artist, std::string("Daft Punk"));
        BETTERAM_CHECK_EQ(analyzed[1].artist, std::string("Justice"));
    }

    std::filesystem::remove_all(test_dir, ec);
}

BETTERAM_TEST(i18n_all_11_languages_rtl_fallback_and_overrides) {
    LocalizationManager i18n;
    const auto langs = i18n.available_languages();
    BETTERAM_CHECK_EQ(langs.size(), 11u);

    const std::vector<std::string> expected_codes = {
        "en", "ar", "es", "fr", "de", "pt", "it", "ru", "ja", "ko", "zh-CN"
    };
    const std::vector<std::string> required_keys = {
        "app.title",
        "tab.all", "tab.themes", "tab.fx", "tab.eq", "tab.bundles", "tab.studio", "tab.stats_social", "tab.dj_lab",
        "btn.enable", "btn.disable", "btn.reset", "btn.apply", "btn.save", "btn.refresh", "btn.export", "btn.record", "btn.stop_rec",
        "sec.custom_themes", "sec.discord", "sec.lastfm", "sec.listening_stats", "sec.new_releases",
        "sec.device_auto_eq", "sec.desktop_lyrics", "sec.visualizer", "sec.hotkeys_tray",
        "sec.dj_set_builder", "sec.cue_ab_loops", "sec.mixtape_recorder", "sec.language", "sec.compat_status",
        "status.active", "status.ready", "status.recording", "status.saved",
    };

    for (const auto& code : expected_codes) {
        BETTERAM_CHECK(i18n.set_language(code));
        BETTERAM_CHECK_EQ(i18n.current_language(), code);
        BETTERAM_CHECK_EQ(i18n.is_rtl(), code == "ar");

        for (const auto& key : required_keys) {
            const std::string translated = i18n.tr(key);
            BETTERAM_CHECK(!translated.empty());
            BETTERAM_CHECK(translated != key);
        }
    }

    // Spot-check authentic native translations
    BETTERAM_CHECK(i18n.set_language("ar"));
    BETTERAM_CHECK(i18n.is_rtl());
    BETTERAM_CHECK_EQ(i18n.tr("tab.dj_lab"), std::string("مختبر الدي جي"));

    BETTERAM_CHECK(i18n.set_language("ja"));
    BETTERAM_CHECK(!i18n.is_rtl());
    BETTERAM_CHECK_EQ(i18n.tr("tab.themes"), std::string("テーマ"));

    BETTERAM_CHECK(i18n.set_language("ko"));
    BETTERAM_CHECK_EQ(i18n.tr("tab.eq"), std::string("이퀄라이저"));

    BETTERAM_CHECK(i18n.set_language("zh_cn")); // Case-insensitive + underscore normalization
    BETTERAM_CHECK_EQ(i18n.current_language(), std::string("zh-CN"));
    BETTERAM_CHECK_EQ(i18n.tr("tab.dj_lab"), std::string("DJ 实验室"));

    // Invalid language code must not disturb current language
    BETTERAM_CHECK(!i18n.set_language("xx-INVALID"));
    BETTERAM_CHECK_EQ(i18n.current_language(), std::string("zh-CN"));

    // Fallback behavior for unknown keys
    BETTERAM_CHECK_EQ(i18n.tr("custom.unknown_key", "English Fallback"), std::string("English Fallback"));
    BETTERAM_CHECK_EQ(i18n.tr("custom.unknown_key"), std::string("custom.unknown_key"));

    // JSON user override packs (flat format, nested "strings" format, and malformed file resilience)
    const std::filesystem::path locales_dir =
        std::filesystem::temp_directory_path() / "betteram_test_i18n_locales";
    std::error_code ec;
    std::filesystem::remove_all(locales_dir, ec);
    std::filesystem::create_directories(locales_dir, ec);

    {
        std::ofstream fr_file(locales_dir / "fr.json", std::ios::binary | std::ios::trunc);
        fr_file << R"({"tab.dj_lab": "Studio Mix Perso", "custom.greeting": "Bonjour DJ"})";
    }
    {
        std::ofstream ar_file(locales_dir / "ar.json", std::ios::binary | std::ios::trunc);
        ar_file << R"({"strings": {"btn.save": "حفظ فوري"}})";
    }
    {
        std::ofstream en_file(locales_dir / "en.json", std::ios::binary | std::ios::trunc);
        en_file << R"({"custom.only_in_en": "English Override Fallback"})";
    }
    {
        std::ofstream bad_file(locales_dir / "de.json", std::ios::binary | std::ios::trunc);
        bad_file << "{ invalid json !!!";
    }

    i18n.load_user_overrides_from_dir(locales_dir);

    BETTERAM_CHECK(i18n.set_language("fr"));
    BETTERAM_CHECK_EQ(i18n.tr("tab.dj_lab"), std::string("Studio Mix Perso"));
    BETTERAM_CHECK_EQ(i18n.tr("custom.greeting"), std::string("Bonjour DJ"));
    // Non-overridden key falls back to built-in French
    BETTERAM_CHECK_EQ(i18n.tr("sec.language"), std::string("Langue"));
    // Key defined only in English override falls back cleanly to English override
    BETTERAM_CHECK_EQ(i18n.tr("custom.only_in_en"), std::string("English Override Fallback"));

    BETTERAM_CHECK(i18n.set_language("ar"));
    BETTERAM_CHECK_EQ(i18n.tr("btn.save"), std::string("حفظ فوري"));

    // Malformed de.json did not break German built-ins
    BETTERAM_CHECK(i18n.set_language("de"));
    BETTERAM_CHECK_EQ(i18n.tr("btn.save"), std::string("Speichern"));

    std::filesystem::remove_all(locales_dir, ec);
}

int main() {
    return betteram::test::run_all("betteram_test_dj_planner_and_i18n");
}
