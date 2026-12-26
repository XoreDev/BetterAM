#pragma once

#include "betteram/core/visual_host.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace betteram::win {

// Samples real Win32 visibility, minimize, top-level occlusion, virtual-desktop membership,
// Windows reduced-motion setting, and battery saver state for a given HWND.
[[nodiscard]] betteram::core::PresenceInput sample_window_presence(HWND hwnd, bool playback_active) noexcept;

// Default Discord Application ID for Apple Music / BetterAM Rich Presence (user-configurable).
inline constexpr const char* kDefaultDiscordClientId = "886578863147192350";

// Official Apple Music app icon served directly from Apple's CDN (rendered as Discord badge & fallback).
inline constexpr const char* kAppleMusicIconUrl =
    "https://is1-ssl.mzstatic.com/image/thumb/Purple221/v4/ef/cf/1e/efcf1ef2-c20a-0363-c9eb-4f1de6bad7ec/musicValkyrie-0-0-1x_U007epad-0-1-0-85-220.png/512x512bb.jpg";

enum class DiscordIpcOpcode : std::uint32_t {
    Handshake = 0,
    Frame = 1,
    Close = 2,
    Ping = 3,
    Pong = 4,
};

struct TrackPlaybackState {
    std::string title;
    std::string artist;
    std::string album;
    double duration_sec{0.0};
    double position_sec{0.0};
    bool is_playing{false};
    bool is_lossless{false};
    bool is_atmos{false};
};

struct SocialConfig {
    bool discord_enabled{false};
    std::string discord_client_id{kDefaultDiscordClientId};
    bool lastfm_enabled{false};
    std::string lastfm_api_key;
    std::string lastfm_api_secret;
    std::string lastfm_session_key;
    std::string lastfm_username;
};

struct SocialStatusSnapshot {
    bool discord_connected{false};
    std::string discord_status_text{"Discord disabled"};
    std::uint64_t lastfm_scrobble_count{0};
    std::size_t lastfm_pending_queue_count{0};
    std::string lastfm_status_text{"Last.fm disabled"};
    std::string last_artwork_url;
};

struct LastFmAuthResult {
    bool ok{false};
    std::string session_key;
    std::string username;
    std::string error;
};

struct PendingScrobble {
    std::string artist;
    std::string track;
    std::string album;
    double duration_sec{0.0};
    std::int64_t timestamp_unix{0};
};

struct DecodedDiscordIpcFrame {
    bool ok{false};
    DiscordIpcOpcode opcode{DiscordIpcOpcode::Frame};
    std::uint32_t payload_length{0};
    std::string payload;
};

struct ScrobbleTickAction {
    bool send_now_playing{false};
    bool send_scrobble{false};
    PendingScrobble scrobble_item{};
};

// Resolves %USERPROFILE%\.betteram (falling back to current working directory\.betteram if unavailable).
[[nodiscard]] std::filesystem::path default_betteram_data_dir();

// Pure C++23 RFC 1321 MD5 returning a 32-character lowercase hexadecimal digest.
[[nodiscard]] std::string md5_hex(std::string_view input);

// Computes Last.fm Web Services 2.0 `api_sig`: sorts parameters alphabetically by UTF-8 key,
// excludes "format" and "callback", concatenates raw key+value pairs + api_secret, and MD5-hashes.
[[nodiscard]] std::string compute_lastfm_api_sig(
    const std::map<std::string, std::string>& params,
    std::string_view api_secret);

// Last.fm scrobble threshold: min(50% of duration, 240s) for tracks >= 30s; returns -1.0 if < 30s.
[[nodiscard]] double compute_scrobble_threshold_sec(double duration_sec) noexcept;

// Discord IPC binary framing: 4-byte LE opcode + 4-byte LE length + UTF-8 JSON payload.
[[nodiscard]] std::vector<std::uint8_t> encode_discord_ipc_frame(
    DiscordIpcOpcode opcode,
    std::string_view json_payload);

[[nodiscard]] DecodedDiscordIpcFrame decode_discord_ipc_frame(
    const std::uint8_t* data,
    std::size_t size);

[[nodiscard]] std::string build_discord_handshake_json(std::string_view client_id);

// Builds Discord SET_ACTIVITY payload with type=2 (Listening), details, state ("Artist — Album"),
// timestamps (included only when playing & duration_sec > 0; omitted when paused), and assets.
[[nodiscard]] std::string build_discord_set_activity_json(
    const TrackPlaybackState& track,
    std::string_view artwork_url,
    std::int64_t now_epoch_sec,
    std::uint32_t pid,
    std::string_view nonce);

[[nodiscard]] std::string build_discord_clear_activity_json(
    std::uint32_t pid,
    std::string_view nonce);

// SocialConfig JSON serialization / deserialization (matching %USERPROFILE%\.betteram\social.json).
[[nodiscard]] std::string serialize_social_config_json(const SocialConfig& cfg);

[[nodiscard]] bool deserialize_social_config_json(
    std::string_view json_text,
    SocialConfig& out,
    std::string* error_out = nullptr);

// Normalized cache key and high-res URL upgrade helper for iTunes Search API artwork results.
[[nodiscard]] std::string make_artwork_cache_key(
    std::string_view artist,
    std::string_view album,
    std::string_view title);

[[nodiscard]] std::string upgrade_itunes_artwork_url(std::string_view raw_url);

// Deterministic state machine for Last.fm Now Playing (>= 5s) and Scrobble (>= min(50%, 240s),
// minimum track length 30s, never double-scrobbles the same play, pauses freeze accumulation).
class ScrobbleSessionTracker {
public:
    explicit ScrobbleSessionTracker(double max_step_sec = 300.0) noexcept;

    void reset() noexcept;

    [[nodiscard]] ScrobbleTickAction update(
        const TrackPlaybackState& state,
        double monotonic_now_sec,
        std::int64_t wall_epoch_sec);

    [[nodiscard]] double accumulated_listened_sec() const noexcept { return listened_sec_; }
    [[nodiscard]] bool has_sent_now_playing() const noexcept { return now_playing_sent_; }
    [[nodiscard]] bool has_scrobbled_current() const noexcept { return scrobbled_; }

private:
    double max_step_sec_{300.0};
    bool has_track_{false};
    std::string track_key_;
    std::string title_;
    std::string artist_;
    std::string album_;
    double duration_sec_{0.0};
    double listened_sec_{0.0};
    double last_mono_sec_{0.0};
    double last_position_sec_{0.0};
    std::int64_t started_epoch_sec_{0};
    bool was_playing_{false};
    bool now_playing_sent_{false};
    bool scrobbled_{false};
};

// Thread-safe coordinator for Discord Rich Presence (\\.\pipe\discord-ipc-0..9),
// iTunes Search API high-res album artwork lookup with disk cache, and Last.fm Web Services 2.0
// Now Playing + Scrobbling with offline retry queue.
class SocialPresenceManager {
public:
    explicit SocialPresenceManager(std::filesystem::path data_dir = {});
    ~SocialPresenceManager();

    SocialPresenceManager(const SocialPresenceManager&) = delete;
    SocialPresenceManager& operator=(const SocialPresenceManager&) = delete;
    SocialPresenceManager(SocialPresenceManager&&) = delete;
    SocialPresenceManager& operator=(SocialPresenceManager&&) = delete;

    void start();
    void stop();
    [[nodiscard]] bool is_running() const noexcept;

    void update_playback(const TrackPlaybackState& state);

    bool load_config();
    bool save_config(const SocialConfig& cfg);
    [[nodiscard]] SocialConfig get_config() const;

    [[nodiscard]] SocialStatusSnapshot get_status() const;
    [[nodiscard]] SocialStatusSnapshot get_status_snapshot() const;

    [[nodiscard]] std::string build_lastfm_auth_url() const;

    [[nodiscard]] LastFmAuthResult authenticate_lastfm_mobile(
        std::string_view username,
        std::string_view password,
        std::string_view api_key_override = {},
        std::string_view api_secret_override = {});

    [[nodiscard]] LastFmAuthResult fetch_lastfm_session_from_token(
        std::string_view token,
        std::string_view api_key_override = {},
        std::string_view api_secret_override = {});

    [[nodiscard]] std::string resolve_artwork_url(
        std::string_view title,
        std::string_view artist,
        std::string_view album);

private:
    void worker_loop();
    void load_caches_from_disk();
    void save_artwork_cache_to_disk(const std::unordered_map<std::string, std::string>& cache_copy) const;
    void save_scrobble_queue_to_disk(const std::vector<PendingScrobble>& queue_copy) const;

    std::filesystem::path data_dir_;
    std::filesystem::path config_path_;
    std::filesystem::path artwork_cache_path_;
    std::filesystem::path scrobble_queue_path_;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::thread worker_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_flag_{false};
    bool stop_requested_{false};
    bool config_loaded_{false};
    bool config_dirty_{false};
    bool playback_dirty_{false};

    SocialConfig config_{};
    TrackPlaybackState playback_{};
    SocialStatusSnapshot status_{};

    std::unordered_map<std::string, std::string> artwork_cache_;
    std::unordered_map<std::string, std::chrono::steady_clock::time_point> artwork_miss_until_;
    std::vector<PendingScrobble> pending_scrobbles_;
};

} // namespace betteram::win
