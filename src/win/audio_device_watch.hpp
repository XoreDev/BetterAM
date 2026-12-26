#pragma once

#include "betteram/core/dsp_graph.hpp"

#include <array>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace betteram::win {

struct DefaultAudioEndpointInfo {
    std::string friendly_name;
    betteram::core::StreamFormatInfo mix_format{};
};

// Queries Windows WASAPI default render endpoint name and shared-mode mix format (read-only).
[[nodiscard]] std::optional<DefaultAudioEndpointInfo> query_default_audio_endpoint(std::string* error_out = nullptr);

struct AudioEndpointInfo {
    std::string endpoint_id;
    std::string friendly_name;
    bool is_bluetooth_or_headphone_hint{false};

    [[nodiscard]] bool operator==(const AudioEndpointInfo&) const = default;
};

// Heuristic check for headphones, headsets, earbuds, IEMs, or Bluetooth audio endpoints.
[[nodiscard]] bool infer_bluetooth_or_headphone_hint(std::string_view friendly_name) noexcept;

// Queries the current default eRender/eConsole Windows Core Audio endpoint (read-only).
[[nodiscard]] std::optional<AudioEndpointInfo> query_default_console_audio_endpoint(std::string* error_out = nullptr);

// Live COM Core Audio IMMNotificationClient watcher for default render endpoint switches.
class LiveAudioDeviceWatcher {
public:
    using DeviceChangedCallback = std::function<void(const AudioEndpointInfo&)>;

    LiveAudioDeviceWatcher();
    ~LiveAudioDeviceWatcher();

    LiveAudioDeviceWatcher(const LiveAudioDeviceWatcher&) = delete;
    LiveAudioDeviceWatcher& operator=(const LiveAudioDeviceWatcher&) = delete;
    LiveAudioDeviceWatcher(LiveAudioDeviceWatcher&&) = delete;
    LiveAudioDeviceWatcher& operator=(LiveAudioDeviceWatcher&&) = delete;

    // Sets or replaces the callback invoked when the default render endpoint changes.
    void set_on_device_changed(DeviceChangedCallback callback);

    // Starts the COM MTA worker thread, queries the current default eRender/eConsole endpoint,
    // and registers an IMMNotificationClient for live endpoint/state notifications.
    bool start(DeviceChangedCallback on_device_changed = {}, bool notify_initial = true);

    // Stops notifications, unregisters the COM client, calls CoUninitialize on the worker thread,
    // and joins the worker cleanly.
    void stop();

    [[nodiscard]] bool is_running() const noexcept;
    [[nodiscard]] std::optional<AudioEndpointInfo> current_endpoint() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

struct DeviceAudioProfile {
    std::string endpoint_id;
    std::string friendly_name;
    std::string eq_preset_id{"studio_monitors"};
    std::array<float, 10> band_gains_db{};
    float preamp_db{0.0f};
    bool crossfeed_enabled{false};
    bool night_volume_enabled{false};
    bool atmos_leveler_enabled{false};
    bool bass_boost_enabled{false};
};

// Persistent per-device Auto-EQ & acoustic profile store (%USERPROFILE%\.betteram\device_profiles.json).
class DeviceProfileStore {
public:
    explicit DeviceProfileStore(std::filesystem::path file_path = {});

    [[nodiscard]] static std::filesystem::path default_profiles_path();
    [[nodiscard]] const std::filesystem::path& file_path() const noexcept { return file_path_; }

    bool load(std::string* error_out = nullptr);
    bool save(std::string* error_out = nullptr) const;

    void upsert_profile(const DeviceAudioProfile& profile);
    bool remove_profile(std::string_view endpoint_id);

    // Matches exact endpoint_id first, then case-insensitive friendly_name fallback.
    [[nodiscard]] std::optional<DeviceAudioProfile> find_profile(
        std::string_view endpoint_id,
        std::string_view friendly_name = {}) const;

    [[nodiscard]] std::vector<DeviceAudioProfile> list_profiles() const;

    [[nodiscard]] std::string serialize_json() const;
    bool deserialize_json(std::string_view json_text, std::string* error_out = nullptr);

private:
    std::filesystem::path file_path_;
    mutable std::mutex mutex_;
    std::vector<DeviceAudioProfile> profiles_;
};

} // namespace betteram::win
