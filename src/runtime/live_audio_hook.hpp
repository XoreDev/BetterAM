#pragma once

#include "betteram/core/dsp_graph.hpp"
#include "runtime/audio_telemetry_shm.hpp"

#include <array>
#include <filesystem>
#include <functional>
#include <string>

namespace betteram::runtime {

class AvcfOverlapController;

// Computes the exact analytical magnitude response (in dB) of a DspProfile at the 10 standard EQ frequencies.
[[nodiscard]] std::array<float, kEqBandCount> compute_profile_10band_response_db(
    const betteram::core::DspProfile& profile,
    double sample_rate_hz = 48000.0) noexcept;

// Builds a custom 10-band graphic DspProfile from user-selected dB gains [-12..+12 dB].
[[nodiscard]] betteram::core::DspProfile build_custom_10band_profile(
    const std::array<float, kEqBandCount>& gains_db,
    bool crossfeed_on,
    bool night_mode_on);

// Installs live WASAPI COM vtable hooks (IAudioClient::Initialize/GetService + IAudioRenderClient::GetBuffer/ReleaseBuffer)
// inside AMPLibraryAgent.exe to process Apple Music's real-time stereo audio through RealTimeDspGraph
// and publish live spectrum + VU + Signal-Path telemetry over AudioTelemetryShm.
class LiveAudioHook {
public:
    using LogCallback = std::function<void(const std::string&)>;

    explicit LiveAudioHook(std::filesystem::path data_root, LogCallback on_log = {});
    ~LiveAudioHook();

    LiveAudioHook(const LiveAudioHook&) = delete;
    LiveAudioHook& operator=(const LiveAudioHook&) = delete;

    // Must be called on an MTA COM thread inside AMPLibraryAgent.exe.
    [[nodiscard]] bool install();
    void uninstall();

    // Syncs latest EQ preset / custom 10-band gains and PlaybackEffectsRack bitmask from SHM or SQLite.
    void sync_controls_from_shm_or_db(
        const std::string& db_preset_id,
        const std::string& db_custom_csv,
        bool night_mode_on,
        std::uint64_t db_effects_mask = 0ULL);

    // Syncs SHM v5/v9 native AVFoundationCF overlap & playback-rate controls with AvcfOverlapController.
    void sync_avcf_controls(AvcfOverlapController& avcf, bool db_automix_enabled);

    // Safely restores AVCFQueuePlayer rate to 1.0x on shutdown if modified by BetterAM speed effects.
    void restore_player_rate_if_modified(AvcfOverlapController& avcf);

private:
    std::filesystem::path data_root_;
    LogCallback on_log_;
    bool installed_{false};
};

} // namespace betteram::runtime
