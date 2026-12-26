#include "win/desktop_lyrics_overlay.hpp"
#include "test_framework.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>

using namespace betteram::win;

BETTERAM_TEST(parse_lrc_standard_ms_multitimestamp_unsorted_and_metadata) {
    const std::string raw_lrc =
        "\xEF\xBB\xBF"
        "[ar:Daft Punk]\r\n"
        "[ti:Instant Crush]\r\n"
        "[al:Random Access Memories]\r\n"
        "[by:LRCLIB]\r\n"
        "[offset:+0]\r\n"
        "\r\n"
        "[00:25.500]  Late line with milliseconds  \r\n"
        "[00:12.00][01:02.25]   Chorus repeated twice\t\r\n"
        "[00:05.50]First vocal line\n"
        "[00:18.00]   \n"
        "[00:10]Whole second line\n";

    const ParsedSyncedLyrics parsed = parse_lrc_text(raw_lrc);
    BETTERAM_CHECK(parsed.synced);
    BETTERAM_CHECK_EQ(parsed.lines.size(), std::size_t{5});

    // Sorted chronologically: 5.50, 10.00, 12.00, 25.500, 62.25
    BETTERAM_CHECK_NEAR(parsed.lines[0].time_sec, 5.50, 1e-6);
    BETTERAM_CHECK_EQ(parsed.lines[0].text, "First vocal line");

    BETTERAM_CHECK_NEAR(parsed.lines[1].time_sec, 10.0, 1e-6);
    BETTERAM_CHECK_EQ(parsed.lines[1].text, "Whole second line");

    BETTERAM_CHECK_NEAR(parsed.lines[2].time_sec, 12.0, 1e-6);
    BETTERAM_CHECK_EQ(parsed.lines[2].text, "Chorus repeated twice");

    BETTERAM_CHECK_NEAR(parsed.lines[3].time_sec, 25.5, 1e-6);
    BETTERAM_CHECK_EQ(parsed.lines[3].text, "Late line with milliseconds");

    BETTERAM_CHECK_NEAR(parsed.lines[4].time_sec, 62.25, 1e-6);
    BETTERAM_CHECK_EQ(parsed.lines[4].text, "Chorus repeated twice");

    // Empty and metadata-only input produce unsynced empty result
    const ParsedSyncedLyrics empty_res = parse_lrc_text("[ar:Only Metadata]\n[ti:No Timestamps]\nPlain text");
    BETTERAM_CHECK(!empty_res.synced);
    BETTERAM_CHECK(empty_res.lines.empty());
}

BETTERAM_TEST(resolve_active_lyric_line_before_mid_and_last) {
    const ParsedSyncedLyrics empty{};
    const ActiveLyricPair empty_pair = resolve_active_lyric_line(empty, 10.0);
    BETTERAM_CHECK(!empty_pair.has_lyrics);
    BETTERAM_CHECK(empty_pair.current_line.empty());
    BETTERAM_CHECK(empty_pair.next_line.empty());

    const ParsedSyncedLyrics lyrics = parse_lrc_text(
        "[00:10.00]Line One\n"
        "[00:18.00]Line Two\n"
        "[00:30.00]Final Line\n");
    BETTERAM_CHECK(lyrics.synced);
    BETTERAM_CHECK_EQ(lyrics.lines.size(), std::size_t{3});

    // 1. Before first line
    const ActiveLyricPair before = resolve_active_lyric_line(lyrics, 4.25);
    BETTERAM_CHECK(before.has_lyrics);
    BETTERAM_CHECK(before.current_line.empty());
    BETTERAM_CHECK_EQ(before.next_line, "Line One");
    BETTERAM_CHECK_NEAR(before.line_progress, 0.0, 1e-6);

    // 2. Exact start of first line
    const ActiveLyricPair at_first = resolve_active_lyric_line(lyrics, 10.0);
    BETTERAM_CHECK(at_first.has_lyrics);
    BETTERAM_CHECK_EQ(at_first.current_line, "Line One");
    BETTERAM_CHECK_EQ(at_first.next_line, "Line Two");
    BETTERAM_CHECK_NEAR(at_first.line_progress, 0.0, 1e-6);

    // 3. Mid-song progress (14.0 is halfway between 10.0 and 18.0)
    const ActiveLyricPair mid1 = resolve_active_lyric_line(lyrics, 14.0);
    BETTERAM_CHECK(mid1.has_lyrics);
    BETTERAM_CHECK_EQ(mid1.current_line, "Line One");
    BETTERAM_CHECK_EQ(mid1.next_line, "Line Two");
    BETTERAM_CHECK_NEAR(mid1.line_progress, 0.5, 1e-6);

    // 4. Quarter through second line (21.0 between 18.0 and 30.0 -> 3/12 = 0.25)
    const ActiveLyricPair mid2 = resolve_active_lyric_line(lyrics, 21.0);
    BETTERAM_CHECK(mid2.has_lyrics);
    BETTERAM_CHECK_EQ(mid2.current_line, "Line Two");
    BETTERAM_CHECK_EQ(mid2.next_line, "Final Line");
    BETTERAM_CHECK_NEAR(mid2.line_progress, 0.25, 1e-6);

    // 5. Last line
    const ActiveLyricPair at_last = resolve_active_lyric_line(lyrics, 30.0);
    BETTERAM_CHECK(at_last.has_lyrics);
    BETTERAM_CHECK_EQ(at_last.current_line, "Final Line");
    BETTERAM_CHECK(at_last.next_line.empty());
    BETTERAM_CHECK_NEAR(at_last.line_progress, 0.0, 1e-6);

    const ActiveLyricPair past_last = resolve_active_lyric_line(lyrics, 40.0);
    BETTERAM_CHECK(past_last.has_lyrics);
    BETTERAM_CHECK_EQ(past_last.current_line, "Final Line");
    BETTERAM_CHECK(past_last.next_line.empty());
    BETTERAM_CHECK_NEAR(past_last.line_progress, 1.0, 1e-6);
}

BETTERAM_TEST(lrclib_url_encoding_and_json_parsing) {
    // UTF-8 URL encoding ("Björk", spaces, ampersand, rounded duration)
    const std::string exact_url = build_lrclib_url(
        "Army of Me & You",
        "Bj\xC3\xB6rk",
        "Post",
        234.6);
    BETTERAM_CHECK_EQ(
        exact_url,
        "https://lrclib.net/api/get?track_name=Army%20of%20Me%20%26%20You"
        "&artist_name=Bj%C3%B6rk&album_name=Post&duration=235");

    // Empty album and non-positive duration omitted cleanly
    const std::string minimal_url = build_lrclib_url("Midnight City", "M83", "", 0.0);
    BETTERAM_CHECK_EQ(
        minimal_url,
        "https://lrclib.net/api/get?track_name=Midnight%20City&artist_name=M83");

    const std::string search_url = build_lrclib_search_url("Get Lucky", "Daft Punk");
    BETTERAM_CHECK_EQ(search_url, "https://lrclib.net/api/search?q=Daft%20Punk%20Get%20Lucky");

    // 1. Synced preferred over plain when both present
    const std::string synced_json = R"json({
        "id": 42,
        "trackName": "Instant Crush",
        "artistName": "Daft Punk",
        "syncedLyrics": "[00:08.00]I didn't want to be the one to forget\n[00:13.50]I thought of everything I'd never regret",
        "plainLyrics": "I didn't want to be the one to forget\nI thought of everything I'd never regret"
    })json";
    const auto synced_parsed = parse_lrclib_json(synced_json);
    BETTERAM_CHECK(synced_parsed.has_value());
    BETTERAM_CHECK(synced_parsed->synced);
    BETTERAM_CHECK_EQ(synced_parsed->source, "LRCLIB");
    BETTERAM_CHECK_EQ(synced_parsed->lines.size(), std::size_t{2});
    BETTERAM_CHECK_NEAR(synced_parsed->lines[0].time_sec, 8.0, 1e-6);
    BETTERAM_CHECK_EQ(synced_parsed->lines[0].text, "I didn't want to be the one to forget");
    BETTERAM_CHECK_NEAR(synced_parsed->lines[1].time_sec, 13.5, 1e-6);

    // 2. Plain lyrics fallback when syncedLyrics is null
    const std::string plain_json = R"json({
        "id": 99,
        "syncedLyrics": null,
        "plainLyrics": "First plain line\n\nSecond plain line\r\n"
    })json";
    const auto plain_parsed = parse_lrclib_json(plain_json);
    BETTERAM_CHECK(plain_parsed.has_value());
    BETTERAM_CHECK(!plain_parsed->synced);
    BETTERAM_CHECK_EQ(plain_parsed->source, "LRCLIB (plain)");
    BETTERAM_CHECK_EQ(plain_parsed->lines.size(), std::size_t{2});
    BETTERAM_CHECK_EQ(plain_parsed->lines[0].text, "First plain line");
    BETTERAM_CHECK_EQ(plain_parsed->lines[1].text, "Second plain line");

    const ActiveLyricPair plain_pair = resolve_active_lyric_line(*plain_parsed, 20.0);
    BETTERAM_CHECK(plain_pair.has_lyrics);
    BETTERAM_CHECK_EQ(plain_pair.current_line, "First plain line");
    BETTERAM_CHECK_EQ(plain_pair.next_line, "Second plain line");
    BETTERAM_CHECK_NEAR(plain_pair.line_progress, 0.0, 1e-6);

    // 3. Array response (/api/search) prefers synced result over earlier plain-only result
    const std::string array_json = R"json([
        {"id": 1, "syncedLyrics": null, "plainLyrics": "Unsynced hit"},
        {"id": 2, "syncedLyrics": "[00:04.00]Synced winner", "plainLyrics": "Synced winner"}
    ])json";
    const auto array_parsed = parse_lrclib_json(array_json);
    BETTERAM_CHECK(array_parsed.has_value());
    BETTERAM_CHECK(array_parsed->synced);
    BETTERAM_CHECK_EQ(array_parsed->lines.size(), std::size_t{1});
    BETTERAM_CHECK_EQ(array_parsed->lines[0].text, "Synced winner");

    // 4. Empty / instrumental / malformed JSON return nullopt
    BETTERAM_CHECK(!parse_lrclib_json(R"json({"instrumental": true, "syncedLyrics": null, "plainLyrics": null})json").has_value());
    BETTERAM_CHECK(!parse_lrclib_json("{not valid json").has_value());
    BETTERAM_CHECK(!parse_lrclib_json("").has_value());
}

BETTERAM_TEST(config_json_cache_key_and_offline_overlay_lifecycle) {
    // Cache key normalization
    BETTERAM_CHECK_EQ(
        make_lyrics_cache_key("  Daft   Punk ", "Instant\tCrush", "Random Access Memories"),
        "daft punk|instant crush|random access memories");
    BETTERAM_CHECK_EQ(
        make_lyrics_cache_key("  M83 ", "Midnight City"),
        "m83|midnight city");
    BETTERAM_CHECK_EQ(
        make_lyrics_cache_key("Bj\xC3\xB6rk", "Hyperballad", ""),
        "bj\xC3\xB6rk|hyperballad");

    // Config JSON serialization / deserialization round-trip
    DesktopLyricsConfig cfg{};
    cfg.enabled = true;
    cfg.click_through_locked = false;
    cfg.pos_x = 320;
    cfg.pos_y = 840;
    cfg.width = 960;
    cfg.font_size_pt = 28.5f;
    cfg.opacity = 0.85f;
    cfg.accent_rgba = 0x38BDF8FFu;
    cfg.show_backdrop = false;

    const std::string json_str = serialize_desktop_lyrics_config_json(cfg);
    DesktopLyricsConfig parsed{};
    std::string err;
    BETTERAM_CHECK(deserialize_desktop_lyrics_config_json(json_str, parsed, &err));
    BETTERAM_CHECK_EQ(parsed.enabled, true);
    BETTERAM_CHECK_EQ(parsed.click_through_locked, false);
    BETTERAM_CHECK_EQ(parsed.pos_x, 320);
    BETTERAM_CHECK_EQ(parsed.pos_y, 840);
    BETTERAM_CHECK_EQ(parsed.width, 960);
    BETTERAM_CHECK_NEAR(parsed.font_size_pt, 28.5f, 1e-4);
    BETTERAM_CHECK_NEAR(parsed.opacity, 0.85f, 1e-4);
    BETTERAM_CHECK_EQ(parsed.accent_rgba, 0x38BDF8FFu);
    BETTERAM_CHECK_EQ(parsed.show_backdrop, false);

    // Clamping + hex string accent support + malformed rejection
    DesktopLyricsConfig clamped{};
    BETTERAM_CHECK(deserialize_desktop_lyrics_config_json(
        R"json({"width": 99999, "font_size_pt": 2.0, "opacity": 5.0, "accent_rgba": "#112233CC"})json",
        clamped));
    BETTERAM_CHECK_EQ(clamped.width, 2400);
    BETTERAM_CHECK_NEAR(clamped.font_size_pt, 12.0f, 1e-4);
    BETTERAM_CHECK_NEAR(clamped.opacity, 1.0f, 1e-4);
    BETTERAM_CHECK_EQ(clamped.accent_rgba, 0x112233CCu);

    DesktopLyricsConfig bad{};
    BETTERAM_CHECK(!deserialize_desktop_lyrics_config_json("{broken", bad, &err));
    BETTERAM_CHECK(!err.empty());

    // Isolated temp directory disk persistence + pre-warmed LRC cache hit (zero network I/O)
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::filesystem::path temp_dir =
        std::filesystem::temp_directory_path() / ("betteram_test_lyrics_" + std::to_string(nonce));
    std::error_code ec;
    std::filesystem::remove_all(temp_dir, ec);
    std::filesystem::create_directories(temp_dir, ec);

    // Pre-populate lrc_cache.json to verify <1 ms offline disk cache hit
    {
        nlohmann::json cache_doc = {
            {"version", 2},
            {"entries", {
                {"daft punk|instant crush|random access memories", {
                    {"synced", true},
                    {"source", "LRCLIB"},
                    {"lines", {
                        {{"t", 5.0}, {"s", "Cached first line"}},
                        {{"t", 12.0}, {"s", "Cached second line"}},
                    }},
                }},
                {"sherine|btmanna ansak|btmanna ansak", {
                    {"synced", true},
                    {"source", "Apple Music TTML"},
                    {"duration", 172.65},
                    {"lines", {
                        {{"t", 9.10}, {"s", "\xD8\xA8\xD8\xAA\xD9\x85\xD9\x86\xD9\x89 \xD8\xA3\xD9\x86\xD8\xB3\xD8\xA7\xD9\x83"}},
                        {{"t", 14.50}, {"s", "\xD9\x88\xD8\xA3\xD9\x86\xD8\xB3\xD9\x89 \xD8\xA5\xD9\x86 \xD8\xA3\xD9\x86\xD8\xA7 \xD8\xAD\xD8\xA8\xD9\x8A\xD8\xAA\xD9\x83 \xD9\x8A\xD9\x88\xD9\x85"}},
                    }},
                }},
                {"plain artist|plain track|plain album", {
                    {"synced", false},
                    {"source", "LRCLIB"},
                    {"lines", {
                        {{"t", 0.0}, {"s", "Unsynced plain line one"}},
                        {{"t", 0.0}, {"s", "Unsynced plain line two"}},
                        {{"t", 0.0}, {"s", "Unsynced plain line three"}},
                        {{"t", 0.0}, {"s", "Unsynced plain line four"}},
                    }},
                }},
            }},
        };
        std::ofstream ofs(temp_dir / L"lrc_cache.json", std::ios::binary | std::ios::trunc);
        ofs << cache_doc.dump();
    }

    {
        DesktopLyricsOverlay overlay1(temp_dir);
        DesktopLyricsConfig disk_cfg{};
        disk_cfg.enabled = false;
        disk_cfg.click_through_locked = true;
        disk_cfg.width = 900;
        disk_cfg.font_size_pt = 26.0f;
        disk_cfg.accent_rgba = 0xFA4659FFu;
        BETTERAM_CHECK(overlay1.save_config(disk_cfg));

        DesktopLyricsOverlay overlay2(temp_dir);
        BETTERAM_CHECK(overlay2.load_config());
        BETTERAM_CHECK_EQ(overlay2.get_config().width, 900);
        BETTERAM_CHECK_EQ(overlay2.get_status_text(), "Overlay hidden");

        // Start overlay, hit pre-seeded cache with zero network I/O, test live Apple Music override
        overlay2.start();
        BETTERAM_CHECK(overlay2.is_running());

        DesktopLyricsConfig enabled_cfg = overlay2.get_config();
        enabled_cfg.enabled = true;
        overlay2.set_config(enabled_cfg);
        overlay2.set_accent_rgba(0xFF375FFFu);
        BETTERAM_CHECK_EQ(overlay2.get_config().accent_rgba, 0xFF375FFFu);

        overlay2.update_playback(
            "Instant Crush",
            "Daft Punk",
            "Random Access Memories",
            7.0,
            337.0,
            true);
        BETTERAM_CHECK_EQ(overlay2.get_status_text(), "Synced lyrics active (LRCLIB)");

        // When Apple Music's own live Lyrics panel is open, official Apple Music Live beats
        // community LRCLIB (preventing delayed community LRC on Arabic/international tracks),
        // while official Apple Music TTML takes top priority over UI scraping!
        overlay2.push_live_lyric_lines("Live Apple Lyric", "Next Apple Lyric");
        BETTERAM_CHECK_EQ(overlay2.get_status_text(), "Synced lyrics active (Apple Music Live)");
        BETTERAM_CHECK_EQ(overlay2.get_current_lyric_pair().current_line, "Live Apple Lyric");

        overlay2.push_live_lyric_lines("", "");
        BETTERAM_CHECK_EQ(overlay2.get_status_text(), "Synced lyrics active (LRCLIB)");

        // Official Apple Music TTML takes top priority over UI scraping so a stale panel never freezes it.
        overlay2.update_playback("Btmanna Ansak", "Sherine", "Btmanna Ansak", 10.0, 172.65, true);
        overlay2.push_live_lyric_lines("Stale Scraped Line", "Stale Next");
        BETTERAM_CHECK_EQ(overlay2.get_status_text(), "Synced lyrics active (Apple Music TTML)");
        BETTERAM_CHECK_EQ(
            overlay2.get_current_lyric_pair().current_line,
            "\xD8\xA8\xD8\xAA\xD9\x85\xD9\x86\xD9\x89 \xD8\xA3\xD9\x86\xD8\xB3\xD8\xA7\xD9\x83");
        overlay2.push_live_lyric_lines("", "");

        // Switch back to Instant Crush for timeline progression & seek tests.
        overlay2.update_playback("Instant Crush", "Daft Punk", "Random Access Memories", 7.0, 337.0, true);
        BETTERAM_CHECK_EQ(overlay2.get_status_text(), "Synced lyrics active (LRCLIB)");

        // Verify live line progression across position updates and marquee-duplicated ticker titles
        const auto pair_at_7 = overlay2.get_current_lyric_pair();
        BETTERAM_CHECK(pair_at_7.has_lyrics);
        BETTERAM_CHECK_EQ(pair_at_7.current_line, "Cached first line");
        BETTERAM_CHECK_EQ(pair_at_7.next_line, "Cached second line");

        // Advance to 13s with TickerTapeControl-duplicated title/album — must NOT reset lyrics and MUST advance line!
        overlay2.update_playback(
            "Instant Crush   Instant Crush",
            "Daft Punk",
            "Random Access Memories   Random Access Memories",
            13.0,
            337.0,
            true);
        BETTERAM_CHECK_EQ(overlay2.get_status_text(), "Synced lyrics active (LRCLIB)");
        const auto pair_at_13 = overlay2.get_current_lyric_pair();
        BETTERAM_CHECK(pair_at_13.has_lyrics);
        BETTERAM_CHECK_EQ(pair_at_13.current_line, "Cached second line");
        BETTERAM_CHECK(pair_at_13.next_line.empty());

        // Seek backwards to 6s while paused — must snap back to first line immediately!
        overlay2.update_playback("Instant Crush", "Daft Punk", "", 6.0, 337.0, false);
        const auto pair_seek_back = overlay2.get_current_lyric_pair();
        BETTERAM_CHECK(pair_seek_back.has_lyrics);
        BETTERAM_CHECK_EQ(pair_seek_back.current_line, "Cached first line");
        BETTERAM_CHECK_EQ(pair_seek_back.next_line, "Cached second line");

        // Disable floating desktop overlay while keeping external consumer (Lyrics Cinema) active:
        // status reports overlay hidden, yet get_current_lyric_pair() still streams synced lines
        // and line_change_callback fires immediately on line changes!
        std::mutex cb_mu;
        std::string cb_cur;
        std::string cb_next;
        overlay2.set_line_change_callback([&cb_mu, &cb_cur, &cb_next](std::string cur, std::string next) {
            std::lock_guard<std::mutex> lk(cb_mu);
            cb_cur = std::move(cur);
            cb_next = std::move(next);
        });
        auto hidden_cfg = overlay2.get_config();
        hidden_cfg.enabled = false;
        overlay2.set_config(hidden_cfg);
        overlay2.set_external_consumer_active(true);
        BETTERAM_CHECK_EQ(overlay2.get_status_text(), "Overlay hidden");
        const auto cinema_pair = overlay2.get_current_lyric_pair();
        BETTERAM_CHECK(cinema_pair.has_lyrics);
        overlay2.update_playback("Instant Crush", "Daft Punk", "", 13.0, 337.0, true);
        for (int wait_i = 0; wait_i < 25; ++wait_i) {
            std::string got;
            {
                std::lock_guard<std::mutex> lk(cb_mu);
                got = cb_cur;
            }
            if (got == "Cached second line") break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        {
            std::lock_guard<std::mutex> lk(cb_mu);
            BETTERAM_CHECK_EQ(cb_cur, "Cached second line");
        }
        overlay2.set_line_change_callback(nullptr);

        // When no synced LRCLIB exists (unsynced/plain track), plain lyrics auto-pace proportionally
        // across duration_sec instead of freezing on line 0, AND Apple Music Live scrape works as fallback.
        auto shown_cfg = overlay2.get_config();
        shown_cfg.enabled = true;
        overlay2.set_config(shown_cfg);
        overlay2.update_playback("Plain Track", "Plain Artist", "Plain Album", 20.0, 200.0, false);
        const auto plain_early = overlay2.get_current_lyric_pair();
        BETTERAM_CHECK_EQ(plain_early.current_line, "Unsynced plain line one");
        overlay2.update_playback("Plain Track", "Plain Artist", "Plain Album", 170.0, 200.0, false);
        const auto plain_late = overlay2.get_current_lyric_pair();
        BETTERAM_CHECK_EQ(plain_late.current_line, "Unsynced plain line four");

        overlay2.push_live_lyric_lines("Live Apple Lyric", "Next Apple Lyric");
        BETTERAM_CHECK_EQ(overlay2.get_status_text(), "Synced lyrics active (Apple Music Live)");
        BETTERAM_CHECK_EQ(overlay2.get_current_lyric_pair().current_line, "Live Apple Lyric");

        // Verify sub-millisecond hardware clock override & per-track sync offset nudge!
        double mock_hw_pos = 11.95;
        overlay2.set_hardware_clock_provider([&mock_hw_pos](double& pos, double& dur, float& rate) {
            pos = mock_hw_pos;
            dur = 337.0;
            rate = 1.0f;
            return true;
        });
        overlay2.update_playback("Instant Crush", "Daft Punk", "Random Access Memories", 5.0, 337.0, true);
        // Hardware clock at 11.95s + default +0.22s visual lead-in = 12.17s >= 12.0s -> ALREADY on second line!
        const auto hw_pair = overlay2.get_current_lyric_pair();
        BETTERAM_CHECK_EQ(hw_pair.current_line, "Cached second line");
        // Nudge sync -0.50s (total -0.28s): 11.95 - 0.28 = 11.67s < 12.0s -> snaps back to first line!
        const double new_off = overlay2.adjust_track_sync_offset(-0.50, false);
        BETTERAM_CHECK(new_off < -0.20);
        BETTERAM_CHECK_EQ(overlay2.get_current_lyric_pair().current_line, "Cached first line");
        overlay2.adjust_track_sync_offset(0.0, true);
        overlay2.set_hardware_clock_provider(nullptr);

        // Verify duration-aware LRCLIB search candidate selection picks closest master duration!
        const std::string multi_json =
            R"([{"duration":240.0,"syncedLyrics":"[00:10.00] Radio edit line"},)"
            R"({"duration":286.3,"syncedLyrics":"[00:10.00] Exact album master line"}])";
        const auto best = parse_lrclib_json(multi_json, 286.2);
        BETTERAM_CHECK(best.has_value());
        BETTERAM_CHECK(best->synced);
        BETTERAM_CHECK_EQ(best->lines[0].text, "Exact album master line");
        BETTERAM_CHECK_EQ(cinema_pair.current_line, "Cached first line");
        overlay2.set_external_consumer_active(false);

        overlay2.stop();
        BETTERAM_CHECK(!overlay2.is_running());
    }

    std::filesystem::remove_all(temp_dir, ec);
}

BETTERAM_TEST(multi_monitor_and_nine_point_placement_math) {
    // Primary monitor (1920x1040 work area)
    const DesktopLyricsMonitorInfo mon1{0, true, 0, 0, 1920, 1040, "Monitor 1 (Primary)"};
    // Secondary monitor to the LEFT (negative coordinates: -2560..0)
    const DesktopLyricsMonitorInfo mon2{1, false, -2560, 0, 0, 1400, "Monitor 2"};
    // Tertiary monitor to the RIGHT (1920..3840)
    const DesktopLyricsMonitorInfo mon3{2, false, 1920, 0, 3840, 1040, "Monitor 3"};

    const auto [tlx, tly] = compute_anchored_overlay_point(DesktopLyricsAnchor::TopLeft, mon1, 520, 140);
    BETTERAM_CHECK_EQ(tlx, 28);
    BETTERAM_CHECK_EQ(tly, 28);

    const auto [tcx, tcy] = compute_anchored_overlay_point(DesktopLyricsAnchor::TopCenter, mon1, 860, 140);
    BETTERAM_CHECK_EQ(tcx, (1920 - 860) / 2);
    BETTERAM_CHECK_EQ(tcy, 28);

    const auto [trx, try_] = compute_anchored_overlay_point(DesktopLyricsAnchor::TopRight, mon1, 520, 140);
    BETTERAM_CHECK_EQ(trx, 1920 - 520 - 28);
    BETTERAM_CHECK_EQ(try_, 28);

    const auto [mlx, mly] = compute_anchored_overlay_point(DesktopLyricsAnchor::MiddleLeft, mon2, 520, 140);
    BETTERAM_CHECK_EQ(mlx, -2560 + 28);
    BETTERAM_CHECK_EQ(mly, (1400 - 140) / 2);

    const auto [mrx, mry] = compute_anchored_overlay_point(DesktopLyricsAnchor::MiddleRight, mon3, 520, 140);
    BETTERAM_CHECK_EQ(mrx, 3840 - 520 - 28);
    BETTERAM_CHECK_EQ(mry, (1040 - 140) / 2);

    const auto [bcx, bcy] = compute_anchored_overlay_point(DesktopLyricsAnchor::BottomCenter, mon3, 860, 140);
    BETTERAM_CHECK_EQ(bcx, 1920 + (1920 - 860) / 2);
    BETTERAM_CHECK_EQ(bcy, 1040 - 140 - 92);

    const auto [cx, cy] = compute_anchored_overlay_point(DesktopLyricsAnchor::Custom, mon1, 860, 140, 412, 622);
    BETTERAM_CHECK_EQ(cx, 412);
    BETTERAM_CHECK_EQ(cy, 622);

    // JSON round-trip for monitor_index & anchor
    DesktopLyricsConfig cfg{};
    cfg.monitor_index = 2;
    cfg.anchor = DesktopLyricsAnchor::TopRight;
    cfg.width = 520;
    const std::string j = serialize_desktop_lyrics_config_json(cfg);
    DesktopLyricsConfig parsed{};
    BETTERAM_CHECK(deserialize_desktop_lyrics_config_json(j, parsed));
    BETTERAM_CHECK_EQ(parsed.monitor_index, 2);
    BETTERAM_CHECK_EQ(static_cast<int>(parsed.anchor), static_cast<int>(DesktopLyricsAnchor::TopRight));
    BETTERAM_CHECK_EQ(parsed.width, 520);

    // Enumerate live monitors on host — must return at least 1 valid monitor
    const auto live_mons = enumerate_desktop_lyrics_monitors();
    BETTERAM_CHECK(!live_mons.empty());
    BETTERAM_CHECK_EQ(live_mons[0].index, 0);
}

BETTERAM_TEST(arabic_ttml_rtl_offset_and_native_provider) {
    // 1. RTL script detection (Arabic, Hebrew vs Latin)
    BETTERAM_CHECK(contains_rtl_script("\xD8\xA8\xD8\xAA\xD9\x85\xD9\x86\xD9\x89 \xD8\xA3\xD9\x86\xD8\xB3\xD8\xA7\xD9\x83"));
    BETTERAM_CHECK(contains_rtl_script("\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D"));
    BETTERAM_CHECK(!contains_rtl_script("Take me to the finish line"));
    BETTERAM_CHECK(!contains_rtl_script("123 BPM - 4B (Ab)"));

    // 2. Apple Music official TTML parser (line-level + syllable spans + x-roman/x-translation filtering + XML entities)
    const std::string ttml =
        R"(<?xml version="1.0" encoding="UTF-8"?>)"
        R"(<tt xmlns="http://www.w3.org/ns/ttml" xmlns:ttm="http://www.w3.org/ns/ttml#metadata">)"
        R"(<body dur="02:52.650"><div>)"
        R"(<p begin="00:09.120" end="00:13.400"><span begin="00:09.120" end="00:10.500">)"
        "\xD8\xA8\xD8\xAA\xD9\x85\xD9\x86\xD9\x89 "
        R"(</span><span begin="00:10.500" end="00:13.400">)"
        "\xD8\xA3\xD9\x86\xD8\xB3\xD8\xA7\xD9\x83"
        R"(</span><span ttm:role="x-roman">Btmanna ansak</span><span ttm:role="x-translation">I wish to forget you</span></p>)"
        R"(<p begin="14.5s" end="19.2s">Rock &amp; Roll &#x266A;</p>)"
        R"(</div></body></tt>)";

    const auto parsed = parse_ttml_lyrics(ttml);
    BETTERAM_CHECK(parsed.synced);
    BETTERAM_CHECK_EQ(parsed.source, "Apple Music TTML");
    BETTERAM_CHECK(std::abs(parsed.duration_sec - 172.65) < 0.02);
    BETTERAM_CHECK_EQ(parsed.lines.size(), 2u);
    BETTERAM_CHECK(std::abs(parsed.lines[0].time_sec - 9.12) < 0.01);
    BETTERAM_CHECK_EQ(parsed.lines[0].text, "\xD8\xA8\xD8\xAA\xD9\x85\xD9\x86\xD9\x89 \xD8\xA3\xD9\x86\xD8\xB3\xD8\xA7\xD9\x83");
    BETTERAM_CHECK(std::abs(parsed.lines[1].time_sec - 14.5) < 0.01);
    BETTERAM_CHECK_EQ(parsed.lines[1].text, "Rock & Roll \xE2\x99\xAA");

    // 3. LRC [offset:+1000] shifts timestamps 1.0s earlier (clamped >= 0.0)
    const auto off_lrc = parse_lrc_text("[offset:1000]\n[00:10.50] First line\n[00:00.40] Early line\n");
    BETTERAM_CHECK(off_lrc.synced);
    BETTERAM_CHECK_EQ(off_lrc.lines.size(), 2u);
    BETTERAM_CHECK(std::abs(off_lrc.lines[0].time_sec - 0.0) < 0.001);
    BETTERAM_CHECK(std::abs(off_lrc.lines[1].time_sec - 9.5) < 0.001);

    // 4. LRCLIB multi-duration & artist scoring picks exact 172.65s Sherine master over 206s / 279s / wrong artist
    const std::string arabic_search_json =
        R"([{"artistName":"Wrong Artist","trackName":"Btmanna Ansak","duration":172.6,"syncedLyrics":"[00:09.00] Wrong artist"},)"
        R"({"artistName":"Sherine","trackName":"Btmanna Ansak","duration":206.0,"syncedLyrics":"[00:09.34] Wrong 206s version"},)"
        R"({"artistName":"Sherine","trackName":"Btmanna Ansak","duration":279.0,"syncedLyrics":"[00:09.34] Wrong 279s version"},)"
        R"({"artistName":"Sherine","trackName":"Btmanna Ansak","duration":172.0,"syncedLyrics":"[00:09.25] Exact 172s Sherine master"}])";
    const auto best = parse_lrclib_json(arabic_search_json, 172.65, "Sherine", "Btmanna Ansak");
    BETTERAM_CHECK(best.has_value());
    BETTERAM_CHECK(best->synced);
    BETTERAM_CHECK_EQ(best->lines[0].text, "Exact 172s Sherine master");

    // 5. Native Apple Music lyrics provider delivers official static lyrics for "Wafi" even when LRCLIB has 0 hits
    const auto temp_dir = std::filesystem::temp_directory_path() / L"betteram_test_native_lyrics_wafi";
    std::error_code ec;
    std::filesystem::remove_all(temp_dir, ec);
    {
        DesktopLyricsOverlay overlay(temp_dir);
        overlay.set_native_lyrics_provider([](
            std::string_view title,
            std::string_view /*artist*/,
            std::string_view /*album*/,
            const std::atomic<bool>& /*cancel*/) -> std::optional<ParsedSyncedLyrics> {
            if (title == "Wafi") {
                return parse_plain_lyrics_text(
                    "\xD9\x88\xD8\xA7\xD9\x81\xD9\x8A \xD9\x88\xD9\x85\xD8\xA7 \xD8\xA3\xD8\xAE\xD9\x88\xD9\x86\n"
                    "\xD8\xAD\xD8\xA8\xD9\x8A\xD8\xA8\xD9\x8A \xD8\xA8\xD8\xB9\xD9\x8A\xD9\x88\xD9\x86\xD9\x8A\n"
                    "\xD9\x82\xD9\x84\xD8\xA8\xD9\x8A \xD9\x85\xD8\xB9\xD8\xA7\xD9\x83\n",
                    "Apple Music");
            }
            return std::nullopt;
        });
        overlay.start();
        auto cfg = overlay.get_config();
        cfg.enabled = true;
        overlay.set_config(cfg);
        overlay.update_playback("Wafi", "Mohamed Alsalim", "Naam Enta", 50.0, 247.2, false);
        for (int i = 0; i < 60; ++i) {
            if (overlay.get_current_lyric_pair().has_lyrics) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        const auto pair = overlay.get_current_lyric_pair();
        BETTERAM_CHECK(pair.has_lyrics);
        BETTERAM_CHECK(contains_rtl_script(pair.current_line));
        overlay.stop();
    }
    std::filesystem::remove_all(temp_dir, ec);
}

BETTERAM_TEST(width_modes_tier_selection_hysteresis_and_json_roundtrip) {
    // 1. String & JSON round-trip for all 4 width modes + legacy JSON fallback to Auto
    BETTERAM_CHECK_EQ(desktop_lyrics_width_mode_to_string(DesktopLyricsWidthMode::Auto), "auto");
    BETTERAM_CHECK_EQ(desktop_lyrics_width_mode_to_string(DesktopLyricsWidthMode::Compact), "compact");
    BETTERAM_CHECK_EQ(desktop_lyrics_width_mode_to_string(DesktopLyricsWidthMode::Balanced), "balanced");
    BETTERAM_CHECK_EQ(desktop_lyrics_width_mode_to_string(DesktopLyricsWidthMode::Wide), "wide");
    BETTERAM_CHECK_EQ(static_cast<int>(parse_desktop_lyrics_width_mode("wide")), static_cast<int>(DesktopLyricsWidthMode::Wide));
    BETTERAM_CHECK_EQ(static_cast<int>(parse_desktop_lyrics_width_mode("unknown")), static_cast<int>(DesktopLyricsWidthMode::Auto));

    DesktopLyricsConfig cfg{};
    cfg.width_mode = DesktopLyricsWidthMode::Wide;
    cfg.width = 960;
    const std::string j = serialize_desktop_lyrics_config_json(cfg);
    DesktopLyricsConfig parsed{};
    BETTERAM_CHECK(deserialize_desktop_lyrics_config_json(j, parsed));
    BETTERAM_CHECK_EQ(static_cast<int>(parsed.width_mode), static_cast<int>(DesktopLyricsWidthMode::Wide));
    BETTERAM_CHECK_EQ(parsed.width, 960);

    // Legacy JSON without width_mode defaults cleanly to Auto
    DesktopLyricsConfig legacy{};
    BETTERAM_CHECK(deserialize_desktop_lyrics_config_json(R"json({"width": 520})json", legacy));
    BETTERAM_CHECK_EQ(static_cast<int>(legacy.width_mode), static_cast<int>(DesktopLyricsWidthMode::Auto));
    BETTERAM_CHECK_EQ(legacy.width, 520);

    // 2. Pure 3-tier Auto resolver: short -> Compact (500), medium -> Balanced (680), long -> Wide (960)
    const int w_short  = resolve_auto_lyrics_tier_width(220.0f, 92.0f, 1.0f, 0);
    const int w_medium = resolve_auto_lyrics_tier_width(480.0f, 92.0f, 1.0f, 0);
    const int w_long   = resolve_auto_lyrics_tier_width(720.0f, 92.0f, 1.0f, 0);
    const int w_ultra  = resolve_auto_lyrics_tier_width(980.0f, 92.0f, 1.0f, 0);
    BETTERAM_CHECK_EQ(w_short, 500);
    BETTERAM_CHECK_EQ(w_medium, 680);
    BETTERAM_CHECK_EQ(w_long, 960);
    BETTERAM_CHECK(w_ultra > 960 && w_ultra <= 1160);

    // 3. Shrink hysteresis: staying near the Compact boundary holds Balanced (680),
    //    while a genuinely short line drops cleanly back to Compact (500).
    const int held = resolve_auto_lyrics_tier_width(385.0f, 92.0f, 1.0f, 680);
    BETTERAM_CHECK_EQ(held, 680);
    const int shrunk = resolve_auto_lyrics_tier_width(280.0f, 92.0f, 1.0f, 680);
    BETTERAM_CHECK_EQ(shrunk, 500);

    // 4. Upshift happens immediately without lag
    const int expanded = resolve_auto_lyrics_tier_width(700.0f, 92.0f, 1.0f, 500);
    BETTERAM_CHECK_EQ(expanded, 960);
}

int main() {
    return betteram::test::run_all("betteram_test_desktop_lyrics");
}
