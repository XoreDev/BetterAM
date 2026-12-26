#include "win/presence_win32.hpp"
#include "test_framework.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

using namespace betteram::win;

BETTERAM_TEST(discord_ipc_frame_header_and_roundtrip) {
    const std::string handshake = build_discord_handshake_json("123456789012345678");
    const auto hs_json = nlohmann::json::parse(handshake);
    BETTERAM_CHECK_EQ(hs_json.at("v").get<int>(), 1);
    BETTERAM_CHECK_EQ(hs_json.at("client_id").get<std::string>(), "123456789012345678");

    const std::vector<std::uint8_t> hs_frame =
        encode_discord_ipc_frame(DiscordIpcOpcode::Handshake, handshake);
    BETTERAM_CHECK_EQ(hs_frame.size(), 8U + handshake.size());

    // Little-endian opcode == 0
    BETTERAM_CHECK_EQ(hs_frame[0], static_cast<std::uint8_t>(0));
    BETTERAM_CHECK_EQ(hs_frame[1], static_cast<std::uint8_t>(0));
    BETTERAM_CHECK_EQ(hs_frame[2], static_cast<std::uint8_t>(0));
    BETTERAM_CHECK_EQ(hs_frame[3], static_cast<std::uint8_t>(0));

    // Little-endian length == handshake.size()
    const std::uint32_t expected_len = static_cast<std::uint32_t>(handshake.size());
    BETTERAM_CHECK_EQ(hs_frame[4], static_cast<std::uint8_t>(expected_len & 0xFFU));
    BETTERAM_CHECK_EQ(hs_frame[5], static_cast<std::uint8_t>((expected_len >> 8U) & 0xFFU));
    BETTERAM_CHECK_EQ(hs_frame[6], static_cast<std::uint8_t>((expected_len >> 16U) & 0xFFU));
    BETTERAM_CHECK_EQ(hs_frame[7], static_cast<std::uint8_t>((expected_len >> 24U) & 0xFFU));

    const DecodedDiscordIpcFrame decoded = decode_discord_ipc_frame(hs_frame.data(), hs_frame.size());
    BETTERAM_CHECK(decoded.ok);
    BETTERAM_CHECK(decoded.opcode == DiscordIpcOpcode::Handshake);
    BETTERAM_CHECK_EQ(decoded.payload_length, expected_len);
    BETTERAM_CHECK_EQ(decoded.payload, handshake);

    // Multi-byte length (> 256 bytes) with Frame opcode == 1
    const std::string large_payload(300U, 'x');
    const auto large_frame = encode_discord_ipc_frame(DiscordIpcOpcode::Frame, large_payload);
    BETTERAM_CHECK_EQ(large_frame[0], static_cast<std::uint8_t>(1));
    BETTERAM_CHECK_EQ(large_frame[4], static_cast<std::uint8_t>(300U & 0xFFU));
    BETTERAM_CHECK_EQ(large_frame[5], static_cast<std::uint8_t>((300U >> 8U) & 0xFFU));
    const auto decoded_large = decode_discord_ipc_frame(large_frame.data(), large_frame.size());
    BETTERAM_CHECK(decoded_large.ok);
    BETTERAM_CHECK(decoded_large.opcode == DiscordIpcOpcode::Frame);
    BETTERAM_CHECK_EQ(decoded_large.payload.size(), 300U);

    // Reject truncated and invalid frames
    BETTERAM_CHECK(!decode_discord_ipc_frame(nullptr, 16U).ok);
    BETTERAM_CHECK(!decode_discord_ipc_frame(hs_frame.data(), 4U).ok);
    BETTERAM_CHECK(!decode_discord_ipc_frame(hs_frame.data(), hs_frame.size() - 1U).ok);

    std::vector<std::uint8_t> bad_op = hs_frame;
    bad_op[0] = 99U;
    BETTERAM_CHECK(!decode_discord_ipc_frame(bad_op.data(), bad_op.size()).ok);
}

BETTERAM_TEST(discord_set_activity_and_clear_payload_layout) {
    TrackPlaybackState playing{};
    playing.title = "Instant Crush";
    playing.artist = "Daft Punk";
    playing.album = "Random Access Memories";
    playing.duration_sec = 337.0;
    playing.position_sec = 45.0;
    playing.is_playing = true;
    playing.is_lossless = true;
    playing.is_atmos = false;

    const std::string art_url = "https://is1-ssl.mzstatic.com/image/thumb/Music/600x600bb.jpg";
    const std::int64_t now_epoch = 1700001000;
    const std::string set_json_str =
        build_discord_set_activity_json(playing, art_url, now_epoch, 4242U, "betteram-1");

    const auto set_json = nlohmann::json::parse(set_json_str);
    BETTERAM_CHECK_EQ(set_json.at("cmd").get<std::string>(), "SET_ACTIVITY");
    BETTERAM_CHECK_EQ(set_json.at("nonce").get<std::string>(), "betteram-1");
    BETTERAM_CHECK_EQ(set_json.at("args").at("pid").get<std::uint32_t>(), 4242U);

    const auto& act = set_json.at("args").at("activity");
    BETTERAM_CHECK_EQ(act.at("type").get<int>(), 2);
    BETTERAM_CHECK_EQ(act.at("details").get<std::string>(), "Instant Crush");
    BETTERAM_CHECK_EQ(act.at("state").get<std::string>(), "Daft Punk");

    BETTERAM_CHECK(act.contains("timestamps"));
    BETTERAM_CHECK_EQ(act.at("timestamps").at("start").get<std::int64_t>(), now_epoch - 45);
    BETTERAM_CHECK_EQ(act.at("timestamps").at("end").get<std::int64_t>(), (now_epoch - 45) + 337);

    const auto& assets = act.at("assets");
    BETTERAM_CHECK_EQ(assets.at("large_image").get<std::string>(), art_url);
    BETTERAM_CHECK_EQ(assets.at("large_text").get<std::string>(), "Random Access Memories");
    BETTERAM_CHECK_EQ(assets.at("small_image").get<std::string>(), std::string(kAppleMusicIconUrl));
    BETTERAM_CHECK_EQ(assets.at("small_text").get<std::string>(), "Apple Music \xE2\x80\xA2 Lossless");
    BETTERAM_CHECK(act.contains("buttons"));
    BETTERAM_CHECK_EQ(act.at("buttons").at(0).at("label").get<std::string>(), "Listen on Apple Music");

    // Paused track omits timestamps and uses official Apple Music icon fallback + Paused badge
    TrackPlaybackState paused = playing;
    paused.is_playing = false;
    paused.is_atmos = true;
    const auto paused_json = nlohmann::json::parse(
        build_discord_set_activity_json(paused, "", now_epoch, 4242U, "betteram-2"));
    const auto& paused_act = paused_json.at("args").at("activity");
    BETTERAM_CHECK(!paused_act.contains("timestamps"));
    BETTERAM_CHECK_EQ(paused_act.at("assets").at("large_image").get<std::string>(), std::string(kAppleMusicIconUrl));
    BETTERAM_CHECK_EQ(paused_act.at("assets").at("small_image").get<std::string>(), std::string(kAppleMusicIconUrl));
    BETTERAM_CHECK_EQ(
        paused_act.at("assets").at("small_text").get<std::string>(),
        "Apple Music \xE2\x80\xA2 Paused");

    // Clear activity payload sets activity to null
    const auto clear_json = nlohmann::json::parse(build_discord_clear_activity_json(4242U, "betteram-3"));
    BETTERAM_CHECK_EQ(clear_json.at("cmd").get<std::string>(), "SET_ACTIVITY");
    BETTERAM_CHECK_EQ(clear_json.at("args").at("pid").get<std::uint32_t>(), 4242U);
    BETTERAM_CHECK(clear_json.at("args").at("activity").is_null());

    // Long details field is clamped cleanly <= 128 bytes
    TrackPlaybackState long_track = playing;
    long_track.title = std::string(180U, 'A');
    const auto long_json = nlohmann::json::parse(
        build_discord_set_activity_json(long_track, "", now_epoch, 4242U, "betteram-4"));
    BETTERAM_CHECK(long_json.at("args").at("activity").at("details").get<std::string>().size() <= 128U);
}

BETTERAM_TEST(md5_rfc1321_and_lastfm_api_sig_vectors) {
    // Standard RFC 1321 MD5 test vectors
    BETTERAM_CHECK_EQ(md5_hex(""), "d41d8cd98f00b204e9800998ecf8427e");
    BETTERAM_CHECK_EQ(md5_hex("abc"), "900150983cd24fb0d6963f7d28e17f72");
    BETTERAM_CHECK_EQ(md5_hex("message digest"), "f96b697d7cb7938d525a2f31aaf161d0");
    BETTERAM_CHECK_EQ(md5_hex("abcdefghijklmnopqrstuvwxyz"), "c3fcd3d76192e4007dfb496cca67e13b");

    // Last.fm Web Services 2.0 api_sig: alphabetical key order, excludes "format" and "callback"
    std::map<std::string, std::string> params = {
        {"method", "track.scrobble"},
        {"api_key", "my_api_key"},
        {"sk", "my_session_key"},
        {"artist", "Daft Punk"},
        {"track", "Get Lucky"},
        {"timestamp", "1700000000"},
        {"format", "json"},
        {"callback", "ignored_cb"}
    };
    BETTERAM_CHECK_EQ(
        compute_lastfm_api_sig(params, "my_api_secret"),
        "825ececc3f7faca7b4adcbd8e25e10da");

    // UTF-8 multi-byte artist signing vector ("Björk")
    std::map<std::string, std::string> utf8_params = {
        {"token", "abc999"},
        {"method", "auth.getSession"},
        {"api_key", "k123"},
        {"artist", "Bj\xC3\xB6rk"}
    };
    BETTERAM_CHECK_EQ(
        compute_lastfm_api_sig(utf8_params, "sec456"),
        "b5fdfe0d23f04d489fad2294db0b67aa");
}

BETTERAM_TEST(scrobble_threshold_and_session_tracker_rules) {
    // Threshold math: <30s ineligible, else min(50%, 240s)
    BETTERAM_CHECK(compute_scrobble_threshold_sec(0.0) < 0.0);
    BETTERAM_CHECK(compute_scrobble_threshold_sec(29.9) < 0.0);
    BETTERAM_CHECK_NEAR(compute_scrobble_threshold_sec(30.0), 15.0, 1e-6);
    BETTERAM_CHECK_NEAR(compute_scrobble_threshold_sec(200.0), 100.0, 1e-6);
    BETTERAM_CHECK_NEAR(compute_scrobble_threshold_sec(480.0), 240.0, 1e-6);
    BETTERAM_CHECK_NEAR(compute_scrobble_threshold_sec(900.0), 240.0, 1e-6);

    // 1. Short track (< 30s) must NEVER scrobble, even if played to completion
    ScrobbleSessionTracker tracker(300.0);
    TrackPlaybackState short_track{
        .title = "Interlude",
        .artist = "Artist A",
        .album = "Album A",
        .duration_sec = 25.0,
        .position_sec = 0.0,
        .is_playing = true,
    };
    auto act = tracker.update(short_track, 100.0, 1700000100);
    BETTERAM_CHECK(!act.send_now_playing);
    BETTERAM_CHECK(!act.send_scrobble);

    short_track.position_sec = 6.0;
    act = tracker.update(short_track, 106.0, 1700000106);
    BETTERAM_CHECK(act.send_now_playing);
    BETTERAM_CHECK(!act.send_scrobble);

    short_track.position_sec = 24.0;
    act = tracker.update(short_track, 124.0, 1700000124);
    BETTERAM_CHECK(!act.send_now_playing);
    BETTERAM_CHECK(!act.send_scrobble);

    // 2. Standard 200s track -> 50% threshold = 100s, pause freezes accumulation, no double-scrobble
    TrackPlaybackState std_track{
        .title = "Midnight City",
        .artist = "M83",
        .album = "Hurry Up, We're Dreaming",
        .duration_sec = 200.0,
        .position_sec = 0.0,
        .is_playing = true,
    };
    act = tracker.update(std_track, 200.0, 1700000200);
    BETTERAM_CHECK(!act.send_now_playing);
    BETTERAM_CHECK(!act.send_scrobble);

    // At 4s: not yet now-playing
    std_track.position_sec = 4.0;
    act = tracker.update(std_track, 204.0, 1700000204);
    BETTERAM_CHECK(!act.send_now_playing);
    BETTERAM_CHECK(!act.send_scrobble);

    // At 5s: now-playing triggers once
    std_track.position_sec = 5.0;
    act = tracker.update(std_track, 205.0, 1700000205);
    BETTERAM_CHECK(act.send_now_playing);
    BETTERAM_CHECK(!act.send_scrobble);

    // Pause for 80s: must NOT accumulate listening time
    std_track.is_playing = false;
    act = tracker.update(std_track, 285.0, 1700000285);
    BETTERAM_CHECK(!act.send_now_playing);
    BETTERAM_CHECK(!act.send_scrobble);
    BETTERAM_CHECK_NEAR(tracker.accumulated_listened_sec(), 5.0, 1e-6);

    // Resume playback, advance 94s -> total 99s (still below 100s threshold)
    std_track.is_playing = true;
    act = tracker.update(std_track, 286.0, 1700000286);
    BETTERAM_CHECK(!act.send_scrobble);
    std_track.position_sec = 99.0;
    act = tracker.update(std_track, 380.0, 1700000380);
    BETTERAM_CHECK(!act.send_scrobble);
    BETTERAM_CHECK_NEAR(tracker.accumulated_listened_sec(), 99.0, 1e-6);

    // Advance 1s -> 100s -> scrobble fires once with original start timestamp!
    std_track.position_sec = 100.0;
    act = tracker.update(std_track, 381.0, 1700000381);
    BETTERAM_CHECK(act.send_scrobble);
    BETTERAM_CHECK_EQ(act.scrobble_item.artist, "M83");
    BETTERAM_CHECK_EQ(act.scrobble_item.track, "Midnight City");
    BETTERAM_CHECK_EQ(act.scrobble_item.timestamp_unix, std::int64_t{1700000200});

    // Continuing playback must NEVER double-scrobble
    std_track.position_sec = 150.0;
    act = tracker.update(std_track, 431.0, 1700000431);
    BETTERAM_CHECK(!act.send_scrobble);
    std_track.position_sec = 195.0;
    act = tracker.update(std_track, 476.0, 1700000476);
    BETTERAM_CHECK(!act.send_scrobble);

    // 3. Long 600s track -> capped at 240s (NOT 300s)
    TrackPlaybackState long_track{
        .title = "Echoes",
        .artist = "Pink Floyd",
        .album = "Meddle",
        .duration_sec = 600.0,
        .position_sec = 0.0,
        .is_playing = true,
    };
    act = tracker.update(long_track, 1000.0, 1700001000);
    BETTERAM_CHECK(!act.send_scrobble);

    long_track.position_sec = 239.0;
    act = tracker.update(long_track, 1239.0, 1700001239);
    BETTERAM_CHECK(act.send_now_playing);
    BETTERAM_CHECK(!act.send_scrobble);

    long_track.position_sec = 240.0;
    act = tracker.update(long_track, 1240.0, 1700001240);
    BETTERAM_CHECK(act.send_scrobble);
    BETTERAM_CHECK_EQ(act.scrobble_item.track, "Echoes");

    long_track.position_sec = 320.0;
    act = tracker.update(long_track, 1320.0, 1700001320);
    BETTERAM_CHECK(!act.send_scrobble);
}

BETTERAM_TEST(social_config_json_and_manager_disk_roundtrip) {
    SocialConfig cfg{};
    cfg.discord_enabled = true;
    cfg.discord_client_id = "999888777666555444";
    cfg.lastfm_enabled = true;
    cfg.lastfm_api_key = "test_api_key_abc";
    cfg.lastfm_api_secret = "test_api_secret_xyz";
    cfg.lastfm_session_key = "test_session_key_123";
    cfg.lastfm_username = "betteram_user";

    const std::string serialized = serialize_social_config_json(cfg);
    SocialConfig parsed{};
    std::string err;
    BETTERAM_CHECK(deserialize_social_config_json(serialized, parsed, &err));
    BETTERAM_CHECK_EQ(parsed.discord_enabled, true);
    BETTERAM_CHECK_EQ(parsed.discord_client_id, "999888777666555444");
    BETTERAM_CHECK_EQ(parsed.lastfm_enabled, true);
    BETTERAM_CHECK_EQ(parsed.lastfm_api_key, "test_api_key_abc");
    BETTERAM_CHECK_EQ(parsed.lastfm_api_secret, "test_api_secret_xyz");
    BETTERAM_CHECK_EQ(parsed.lastfm_session_key, "test_session_key_123");
    BETTERAM_CHECK_EQ(parsed.lastfm_username, "betteram_user");

    // Malformed JSON rejected cleanly
    SocialConfig bad{};
    BETTERAM_CHECK(!deserialize_social_config_json("{not valid json", bad, &err));
    BETTERAM_CHECK(!err.empty());

    // Artwork cache key + high-res upgrade helpers
    BETTERAM_CHECK_EQ(
        make_artwork_cache_key("  Daft Punk ", "Random Access Memories", "Get Lucky"),
        "daft punk|random access memories");
    BETTERAM_CHECK_EQ(
        upgrade_itunes_artwork_url("https://is1-ssl.mzstatic.com/image/thumb/100x100bb.jpg"),
        "https://is1-ssl.mzstatic.com/image/thumb/600x600bb.jpg");

    // Disk round-trip via SocialPresenceManager in an isolated temp directory
    const std::filesystem::path temp_dir =
        std::filesystem::temp_directory_path() /
        ("betteram_test_social_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(temp_dir, ec);

    {
        SocialPresenceManager mgr1(temp_dir);
        SocialConfig disk_cfg = cfg;
        disk_cfg.discord_enabled = false;
        disk_cfg.lastfm_enabled = false;
        BETTERAM_CHECK(mgr1.save_config(disk_cfg));
        BETTERAM_CHECK_EQ(
            mgr1.build_lastfm_auth_url(),
            "https://www.last.fm/api/auth/?api_key=test_api_key_abc");

        SocialPresenceManager mgr2(temp_dir);
        BETTERAM_CHECK(mgr2.load_config());
        const SocialConfig loaded = mgr2.get_config();
        BETTERAM_CHECK_EQ(loaded.discord_client_id, "999888777666555444");
        BETTERAM_CHECK_EQ(loaded.lastfm_api_key, "test_api_key_abc");
        BETTERAM_CHECK_EQ(loaded.lastfm_api_secret, "test_api_secret_xyz");
        BETTERAM_CHECK_EQ(loaded.lastfm_session_key, "test_session_key_123");
        BETTERAM_CHECK_EQ(loaded.lastfm_username, "betteram_user");

        // Clean start/update/status/stop lifecycle with social toggles off (zero network I/O)
        mgr2.start();
        BETTERAM_CHECK(mgr2.is_running());
        mgr2.update_playback(TrackPlaybackState{
            .title = "Test Track",
            .artist = "Test Artist",
            .album = "Test Album",
            .duration_sec = 180.0,
            .position_sec = 10.0,
            .is_playing = false,
        });
        const SocialStatusSnapshot snap = mgr2.get_status_snapshot();
        BETTERAM_CHECK(!snap.discord_connected);
        BETTERAM_CHECK_EQ(snap.discord_status_text, "Discord disabled");
        BETTERAM_CHECK_EQ(snap.lastfm_status_text, "Last.fm disabled");
        mgr2.stop();
        BETTERAM_CHECK(!mgr2.is_running());
    }

    std::filesystem::remove_all(temp_dir, ec);
}

int main() {
    return betteram::test::run_all("betteram_test_social_presence");
}
