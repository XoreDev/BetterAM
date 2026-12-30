#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

namespace betteram::runtime {

// Empirically verified against CoreMedia.dll (Apple Music for Windows x64):
//   CMTimeMake (0x1803477f0), CMTimeMakeWithSeconds (0x180347890), CMTimeGetSeconds (0x180347a90)
//   and AVFoundationCF.dll (AVCFPlayerItemSetAdvanceTimeForOverlappedPlayback,
//   AVCFPlayerItemGetAdvanceTimeForOverlappedPlayback, AVCFPlayerItemGetDuration,
//   AVCFPlayerItemGetCurrentTime, AVCFPlayerItemSetForwardPlaybackEndTime).
//
// Windows x64 ABI: sizeof(CMTime) == 24 (not 1, 2, 4, or 8 bytes), so MSVC x64 passes
// CMTime-by-value arguments via caller-allocated pointer in the slot's integer register
// (RCX/RDX/R8/R9) and returns CMTime-by-value via hidden output pointer in RCX (returning
// RCX in RAX). Declaring this exact 24-byte standard-layout struct and using CMTime by
// value in C function pointer typedefs matches CoreMedia.dll & AVFoundationCF.dll 1:1.
struct CMTime {
    std::int64_t value{0};     // +0x00
    std::int32_t timescale{0}; // +0x08
    std::uint32_t flags{0};    // +0x0C
    std::int64_t epoch{0};     // +0x10
};

static_assert(sizeof(CMTime) == 24, "CMTime must be exactly 24 bytes on x64");
static_assert(alignof(CMTime) == 8, "CMTime must be 8-byte aligned on x64");
static_assert(offsetof(CMTime, value) == 0x00);
static_assert(offsetof(CMTime, timescale) == 0x08);
static_assert(offsetof(CMTime, flags) == 0x0C);
static_assert(offsetof(CMTime, epoch) == 0x10);

constexpr std::uint32_t kCMTimeFlags_Valid = 1u << 0;
constexpr std::uint32_t kCMTimeFlags_HasBeenRounded = 1u << 1;
constexpr std::uint32_t kCMTimeFlags_PositiveInfinity = 1u << 2;
constexpr std::uint32_t kCMTimeFlags_NegativeInfinity = 1u << 3;
constexpr std::uint32_t kCMTimeFlags_Indefinite = 1u << 4;
constexpr std::uint32_t kCMTimeFlags_ImpliedValueFlagsMask =
    kCMTimeFlags_PositiveInfinity | kCMTimeFlags_NegativeInfinity | kCMTimeFlags_Indefinite;

[[nodiscard]] constexpr bool cmtime_is_valid(const CMTime& t) noexcept {
    return (t.flags & kCMTimeFlags_Valid) != 0u;
}

[[nodiscard]] constexpr bool cmtime_is_numeric(const CMTime& t) noexcept {
    return (t.flags & kCMTimeFlags_Valid) != 0u &&
           (t.flags & kCMTimeFlags_ImpliedValueFlagsMask) == 0u &&
           t.timescale > 0;
}

// Verified in AVCFAudioMixInputParametersSetVolumeRampWithMode (0x180007750):
// copies 48 bytes via three 16-byte movups ([rbx], [rbx+10h], [rbx+20h]).
struct CMTimeRange {
    CMTime start{};    // +0x00
    CMTime duration{}; // +0x18
};

static_assert(sizeof(CMTimeRange) == 48, "CMTimeRange must be exactly 48 bytes on x64");
static_assert(alignof(CMTimeRange) == 8, "CMTimeRange must be 8-byte aligned on x64");

// Dynamically resolved exports from AVFoundationCF.dll, CoreMedia.dll, and CoreFoundation.dll.
// Zero hard link dependencies; any missing export remains nullptr so the controller fails open.
struct AvcfResolvedSymbols {
    // --- AVFoundationCF.dll queue/player functions ---
    using QueuePlayerGetTypeIDFn = std::uintptr_t (*)();
    using QueuePlayerCreateFn = void* (*)(void* allocator, void* items_cfarray, void* options_cfdict, void* arg4);
    using QueuePlayerInsertItemFn = std::int32_t (*)(void* queue_player, void* item, void* after_item);
    using QueuePlayerRemoveItemFn = std::int32_t (*)(void* queue_player, void* item);
    using QueuePlayerRemoveAllItemsFn = void (*)(void* queue_player);
    using QueuePlayerAdvanceToNextItemFn = void (*)(void* queue_player);
    using QueuePlayerCopyCurrentItemsFn = void* (*)(void* queue_player);
    using PlayerCopyCurrentItemFn = void* (*)(void* player);
    using PlayerSetRateFn = void (*)(void* player, float rate);
    using PlayerGetRateFn = float (*)(void* player);
    using PlayerSetVolumeFn = void (*)(void* player, float volume);
    using PlayerGetVolumeFn = float (*)(void* player);
    using PlayerCanOverlapBetweenItemsFn = std::uint8_t (*)(void* player, void* item_a, void* item_b);
    using PlayerGetSupportsAdvanceTimeFn = std::uint8_t (*)(void* player);

    // --- AVFoundationCF.dll player item & asset metadata/track functions ---
    using PlayerItemGetAssetFn = void* (*)(void* item); // Get Rule (unretained)
    using PlayerItemCopyTracksFn = void* (*)(void* item); // Copy Rule (CFArrayRef, must CFRelease)
    using PlayerItemTrackCopyAssetTrackFn = void* (*)(void* item_track); // Copy Rule (AVCFAssetTrackRef, must CFRelease)
    using AssetCopyTracksWithMediaTypeFn = void* (*)(void* asset, const void* media_type); // Copy Rule (CFArrayRef, must CFRelease)
    using AssetCopyCommonMetadataFn = void* (*)(void* asset); // Copy Rule (CFArrayRef, must CFRelease)
    using AssetCopyAvailableMetadataFormatsFn = void* (*)(void* asset); // Copy Rule (CFArrayRef, must CFRelease)
    using AssetCopyMetadataForFormatFn = void* (*)(void* asset, const void* format); // Copy Rule (CFArrayRef, must CFRelease)
    using URLAssetCopyURLFn = void* (*)(void* url_asset); // Copy Rule (CFURLRef, must CFRelease)
    using MetadataItemCopyCommonKeyFn = void* (*)(void* metadata_item); // Copy Rule (CFStringRef, must CFRelease)
    using MetadataItemCopyKeyFn = void* (*)(void* metadata_item); // Copy Rule (CFTypeRef, must CFRelease)
    using MetadataItemCopyKeySpaceFn = void* (*)(void* metadata_item); // Copy Rule (CFStringRef, must CFRelease)
    using MetadataItemCopyStringValueFn = void* (*)(void* metadata_item); // Copy Rule (CFStringRef, must CFRelease)
    using MetadataItemCopyNumberValueFn = void* (*)(void* metadata_item); // Copy Rule (CFNumberRef, must CFRelease)
    using PlayerItemIsRenderingSpatialAudioFn = std::uint8_t (*)(void* item);
    using PlayerSetMultichannelAudioStrategyFn = void (*)(void* player, const void* strategy_cfstr);
    using PlayerItemSetAudioTapProcessorFn = void (*)(void* item, void* tap_processor);
    using PlayerItemSetForwardPlaybackEndTimeFn = void (*)(void* item, CMTime end_time);
    using PlayerItemSetAdvanceTimeForOverlappedPlaybackFn = void (*)(void* item, CMTime advance_time);
    using PlayerItemGetAdvanceTimeForOverlappedPlaybackFn = CMTime (*)(void* item);
    using PlayerItemGetDurationFn = CMTime (*)(void* item);
    using PlayerItemGetCurrentTimeFn = CMTime (*)(void* item);
    using PlayerItemSeekToTimeWithToleranceFn =
        void (*)(void* item, CMTime time, CMTime tolerance_before, CMTime tolerance_after);
    using PlayerItemSetAudioMixFn = void (*)(void* item, void* audio_mix);

    // --- AVFoundationCF.dll audio mix functions ---
    using AudioMixCreateMutableFn = void* (*)(void* allocator);
    using AudioMixSetInputParametersFn = void (*)(void* audio_mix, void* input_params_cfarray);
    using AudioMixInputParametersCreateMutableWithTrackFn = void* (*)(void* allocator, void* asset_track);
    using AudioMixInputParametersCreateMutableForCrossFadeWithTrackFn =
        void* (*)(void* allocator, void* track, void* arg3, void* arg4);
    using AudioMixInputParametersSetAudioTimePitchAlgorithmFn =
        void (*)(void* input_params, const void* algorithm_cfstr);
    using AudioMixInputParametersSetVolumeFn = void (*)(void* input_params, float volume, CMTime at_time);
    using AudioMixInputParametersSetVolumeRampFn =
        void (*)(void* input_params, float start_volume, float end_volume, CMTimeRange time_range);
    // Verified in AVCFAudioMixInputParametersCreateMutableForCrossFadeWithTrack (0x180007332):
    // mode = 0 (linear), mode = 1 (logarithmic / equal-power crossfade). 5th arg passed as 64-bit slot on Win64.
    using AudioMixInputParametersSetVolumeRampWithModeFn =
        void (*)(void* input_params, float start_volume, float end_volume, CMTimeRange time_range, std::uintptr_t mode);

    // --- CoreMedia.dll CMTime & MTAudioProcessingTap functions ---
    using CMTimeMakeWithSecondsFn = CMTime (*)(double seconds, std::int32_t preferred_timescale);
    using CMTimeGetSecondsFn = double (*)(CMTime time);
    using CMTimeMakeFn = CMTime (*)(std::int64_t value, std::int32_t timescale);
    using MTAudioProcessingTapCreateFn =
        std::int32_t (*)(void* allocator, const void* callbacks, std::uint32_t flags, void** tap_out);
    using MTAudioProcessingTapGetSourceAudioFn = std::int32_t (*)(
        void* tap,
        std::int64_t number_frames,
        void* buffer_list_in_out,
        std::uint32_t* flags_out,
        CMTimeRange* time_range_out,
        std::int64_t* number_frames_out);
    using MTMultitrackAudioProcessingTapCreateFn =
        std::int32_t (*)(void* allocator, const void* callbacks, std::uint32_t flags, void** tap_out);
    using MTAudioProcessingTapGetTrackSourceAudioFn = std::int32_t (*)(
        void* tap,
        std::int32_t track_id,
        std::int64_t number_frames,
        void* buffer_list_in_out,
        std::uint32_t* flags_out,
        CMTimeRange* time_range_out,
        std::int64_t* number_frames_out);

    // --- CoreFoundation.dll helpers (for leak-free Copy* cleanup, metadata & option inspection) ---
    using CFReleaseFn = void (*)(const void* cf);
    using CFRetainFn = const void* (*)(const void* cf);
    using CFArrayGetCountFn = std::intptr_t (*)(const void* array);
    using CFArrayGetValueAtIndexFn = const void* (*)(const void* array, std::intptr_t idx);
    using CFArrayCreateFn =
        void* (*)(void* allocator, const void** values, std::intptr_t num_values, const void* callbacks);
    using CFDictionaryContainsKeyFn = std::uint8_t (*)(const void* dict, const void* key);
    using CFDictionaryGetValueFn = const void* (*)(const void* dict, const void* key);
    using CFDictionaryGetCountFn = std::intptr_t (*)(const void* dict);
    using CFDictionaryGetKeysAndValuesFn = void (*)(const void* dict, const void** keys, const void** values);
    using CFDictionaryCreateMutableFn =
        void* (*)(void* allocator, std::intptr_t capacity, const void* key_callbacks, const void* value_callbacks);
    using CFDictionaryCreateMutableCopyFn = void* (*)(void* allocator, std::intptr_t capacity, const void* dict);
    using CFDictionarySetValueFn = void (*)(void* dict, const void* key, const void* value);
    using CFBooleanGetValueFn = std::uint8_t (*)(const void* boolean);
    using CFStringGetCStringFn =
        std::uint8_t (*)(const void* str, char* buffer, std::intptr_t buffer_size, std::uint32_t encoding);
    using CFStringGetTypeIDFn = std::uintptr_t (*)();
    using CFNumberGetTypeIDFn = std::uintptr_t (*)();
    using CFNumberGetValueFn = std::uint8_t (*)(const void* number, std::intptr_t the_type, void* value_ptr);
    using CFURLGetStringFn = const void* (*)(const void* url); // Get Rule (unretained CFStringRef)

    // AVFoundationCF.dll
    QueuePlayerGetTypeIDFn queue_player_get_type_id{nullptr};
    QueuePlayerCreateFn queue_player_create{nullptr};
    QueuePlayerInsertItemFn queue_player_insert_item{nullptr};
    QueuePlayerRemoveItemFn queue_player_remove_item{nullptr};
    QueuePlayerRemoveAllItemsFn queue_player_remove_all_items{nullptr};
    QueuePlayerAdvanceToNextItemFn queue_player_advance_to_next{nullptr};
    QueuePlayerCopyCurrentItemsFn queue_player_copy_current_items{nullptr};
    PlayerCopyCurrentItemFn player_copy_current_item{nullptr};
    PlayerSetRateFn player_set_rate{nullptr};
    PlayerGetRateFn player_get_rate{nullptr};
    PlayerSetVolumeFn player_set_volume{nullptr};
    PlayerGetVolumeFn player_get_volume{nullptr};
    PlayerCanOverlapBetweenItemsFn player_can_overlap_between_items{nullptr};
    PlayerGetSupportsAdvanceTimeFn player_get_supports_advance_time{nullptr};
    PlayerItemGetAssetFn item_get_asset{nullptr};
    PlayerItemCopyTracksFn item_copy_tracks{nullptr};
    PlayerItemTrackCopyAssetTrackFn item_track_copy_asset_track{nullptr};
    AssetCopyTracksWithMediaTypeFn asset_copy_tracks_with_media_type{nullptr};
    AssetCopyCommonMetadataFn asset_copy_common_metadata{nullptr};
    AssetCopyAvailableMetadataFormatsFn asset_copy_available_metadata_formats{nullptr};
    AssetCopyMetadataForFormatFn asset_copy_metadata_for_format{nullptr};
    URLAssetCopyURLFn url_asset_copy_url{nullptr};
    MetadataItemCopyCommonKeyFn metadata_item_copy_common_key{nullptr};
    MetadataItemCopyKeyFn metadata_item_copy_key{nullptr};
    MetadataItemCopyKeySpaceFn metadata_item_copy_key_space{nullptr};
    MetadataItemCopyStringValueFn metadata_item_copy_string_value{nullptr};
    MetadataItemCopyNumberValueFn metadata_item_copy_number_value{nullptr};
    PlayerItemIsRenderingSpatialAudioFn item_is_rendering_spatial_audio{nullptr};
    PlayerSetMultichannelAudioStrategyFn player_set_multichannel_strategy{nullptr};
    PlayerItemSetAudioTapProcessorFn item_set_audio_tap_processor{nullptr};
    PlayerItemSetForwardPlaybackEndTimeFn item_set_forward_playback_end_time{nullptr};
    PlayerItemSetAdvanceTimeForOverlappedPlaybackFn item_set_advance_time_for_overlap{nullptr};
    PlayerItemGetAdvanceTimeForOverlappedPlaybackFn item_get_advance_time_for_overlap{nullptr};
    PlayerItemGetDurationFn item_get_duration{nullptr};
    PlayerItemGetCurrentTimeFn item_get_current_time{nullptr};
    PlayerItemSeekToTimeWithToleranceFn item_seek_to_time_with_tolerance{nullptr};
    PlayerItemSetAudioMixFn item_set_audio_mix{nullptr};
    AudioMixCreateMutableFn audio_mix_create_mutable{nullptr};
    AudioMixSetInputParametersFn audio_mix_set_input_parameters{nullptr};
    AudioMixInputParametersCreateMutableWithTrackFn audio_mix_input_create_with_track{nullptr};
    AudioMixInputParametersCreateMutableForCrossFadeWithTrackFn audio_mix_input_create_crossfade{nullptr};
    AudioMixInputParametersSetAudioTimePitchAlgorithmFn audio_mix_input_set_time_pitch_algo{nullptr};
    AudioMixInputParametersSetVolumeFn audio_mix_input_set_volume{nullptr};
    AudioMixInputParametersSetVolumeRampFn audio_mix_input_set_volume_ramp{nullptr};
    AudioMixInputParametersSetVolumeRampWithModeFn audio_mix_input_set_volume_ramp_with_mode{nullptr};
    // Exported data symbols in AVFoundationCF.dll (.rdata pointers to static CFStringRef values).
    const void* const* opt_key_supports_overlap_ptr{nullptr};
    const void* const* notif_overlapped_will_begin_ptr{nullptr};
    const void* const* meta_common_key_title_ptr{nullptr};
    const void* const* meta_common_key_artist_ptr{nullptr};
    const void* const* meta_common_key_album_ptr{nullptr};
    const void* const* meta_common_key_type_ptr{nullptr};
    const void* const* time_pitch_algo_spectral_ptr{nullptr};
    const void* const* media_type_audio_ptr{nullptr};
    const void* const* multichannel_strategy_prefer_stereo_ptr{nullptr};
    const void* const* multichannel_strategy_match_device_ptr{nullptr};

    // CoreMedia.dll
    CMTimeMakeWithSecondsFn cmtime_make_with_seconds{nullptr};
    CMTimeGetSecondsFn cmtime_get_seconds{nullptr};
    CMTimeMakeFn cmtime_make{nullptr};
    MTAudioProcessingTapCreateFn mt_audio_tap_create{nullptr};
    MTAudioProcessingTapGetSourceAudioFn mt_audio_tap_get_source_audio{nullptr};
    MTMultitrackAudioProcessingTapCreateFn mt_multitrack_tap_create{nullptr};
    MTAudioProcessingTapGetTrackSourceAudioFn mt_audio_tap_get_track_source_audio{nullptr};

    // CoreFoundation.dll
    CFReleaseFn cf_release{nullptr};
    CFRetainFn cf_retain{nullptr};
    CFArrayGetCountFn cf_array_get_count{nullptr};
    CFArrayGetValueAtIndexFn cf_array_get_value_at_index{nullptr};
    CFArrayCreateFn cf_array_create{nullptr};
    const void* cf_array_callbacks{nullptr};
    CFDictionaryContainsKeyFn cf_dict_contains_key{nullptr};
    CFDictionaryGetValueFn cf_dict_get_value{nullptr};
    CFDictionaryGetCountFn cf_dict_get_count{nullptr};
    CFDictionaryGetKeysAndValuesFn cf_dict_get_keys_and_values{nullptr};
    CFDictionaryCreateMutableFn cf_dict_create_mutable{nullptr};
    CFDictionaryCreateMutableCopyFn cf_dict_create_mutable_copy{nullptr};
    CFDictionarySetValueFn cf_dict_set_value{nullptr};
    CFBooleanGetValueFn cf_boolean_get_value{nullptr};
    CFStringGetCStringFn cf_string_get_cstring{nullptr};
    CFStringGetTypeIDFn cf_string_get_type_id{nullptr};
    CFNumberGetTypeIDFn cf_number_get_type_id{nullptr};
    CFNumberGetValueFn cf_number_get_value{nullptr};
    CFURLGetStringFn cf_url_get_string{nullptr};
    const void* const* cf_boolean_true_ptr{nullptr};
    const void* cf_dict_key_callbacks{nullptr};
    const void* cf_dict_value_callbacks{nullptr};

    [[nodiscard]] bool can_read_item_times() const noexcept {
        return item_get_duration != nullptr && item_get_current_time != nullptr && cmtime_get_seconds != nullptr;
    }

    [[nodiscard]] bool can_control_overlap() const noexcept {
        return player_copy_current_item != nullptr && cf_release != nullptr &&
               item_set_advance_time_for_overlap != nullptr && item_get_duration != nullptr &&
               cmtime_make_with_seconds != nullptr && cmtime_get_seconds != nullptr;
    }

    [[nodiscard]] bool can_trigger_mix_now() const noexcept {
        return can_control_overlap() && item_set_forward_playback_end_time != nullptr &&
               item_get_current_time != nullptr && cmtime_get_seconds != nullptr;
    }

    [[nodiscard]] bool can_audio_mix() const noexcept {
        return item_set_audio_mix != nullptr && audio_mix_create_mutable != nullptr &&
               audio_mix_set_input_parameters != nullptr && audio_mix_input_create_with_track != nullptr &&
               audio_mix_input_set_volume_ramp_with_mode != nullptr && cf_array_create != nullptr &&
               cf_array_callbacks != nullptr && cf_release != nullptr;
    }

    [[nodiscard]] bool can_audio_tap() const noexcept {
        return item_set_audio_tap_processor != nullptr &&
               ((mt_multitrack_tap_create != nullptr && mt_audio_tap_get_track_source_audio != nullptr) ||
                (mt_audio_tap_create != nullptr && mt_audio_tap_get_source_audio != nullptr));
    }
};

// Transition parameters forwarded from SHM v6 / BetterAM AutoMix planner into isolated per-item TapTransitionDsp.
struct AvcfTapTransitionParams {
    std::uint32_t archetype{1u};          // betteram::core::TapTransitionArchetype (1..6; 0=PassThrough)
    double bass_swap_point{0.50};         // [0.35..0.65] downbeat-snapped bass swap midpoint
    double beat_period_sec{0.50};         // [0.25..1.25] 60.0 / ref_bpm
    double target_tempo_ratio{1.0};       // [0.92..1.08] Signalsmith Stretch speed ramp target
    float semitone_nudge{0.0f};           // -1.0, 0.0, or +1.0 Harmonic Key-Lock semitone nudge
    float loudness_jump_db{0.0f};         // Track B intro LUFS minus Track A outro LUFS
    float vocal_carve_depth_db{-3.5f};    // Vocal-collision mid-carve depth at 2.2 kHz on OutgoingA
    bool enable_harmonic_key_lock{true};
    bool enable_spatial_handoff{true};
    bool beat_quantized_mix_now{true};
    float atmos_gain_trim_db{0.0f};       // Smooth Atmos <-> Stereo loudness trim in dB
};

// Rich metadata extracted directly from Apple's AVCFPlayerItem / AVCFAsset (current itemA or queued itemB).
struct AvcfQueuedTrackMeta {
    bool valid{false};
    std::string title;
    std::string artist;
    std::string album;
    std::string genre;
    std::string local_file_path;
    std::uint32_t track_number{0};
    double duration_sec{0.0};
    double meta_bpm{0.0};
    double soundcheck_lufs{-70.0};
    bool is_atmos{false};
    std::uint32_t channels{0};
    double sample_rate_hz{0.0};
};

// Lightweight diagnostic snapshot of Phase 0 AVFoundationCF probe observations.
struct AvcfProbeSnapshot {
    bool installed{false};
    bool has_active_queue_player{false};
    bool apple_called_set_audio_tap{false};
    bool supports_overlap_option_seen{false};
    std::uint32_t patched_iat_count{0};
    std::uint32_t queue_depth{0};
    double last_item_duration_sec{0.0};
    double last_item_current_sec{0.0};
    double last_advance_time_sec{0.0};
    float last_player_rate{0.0f};
    std::uint64_t hook_event_count{0};
};

struct AvcfSilentStartTelemetry {
    std::uint64_t lead_item_gen{0u};
    std::uint64_t lead_item_insert_tick_ms{0u};
    std::uint64_t tap_prepare_tick_ms{0u};
    std::uint64_t tap_first_process_tick_ms{0u};
    std::uint64_t tap_last_audible_tick_ms{0u};
    float tap_last_peak{0.0f};
    bool overlap_active{false};
    float player_rate{0.0f};
};

// Phase 0 empirical probe & Phase 2 native AVFoundationCF / FigPlayerOverlap controller.
// Runs inside AMPLibraryAgent.exe:
//  - Dynamically resolves AVFoundationCF.dll, CoreMedia.dll, and CoreFoundation.dll exports.
//  - Patches AMPLibraryAgent.exe's PE x64 IAT cleanly for queue/item/rate/tap observation.
//  - Logs non-blocking empirical telemetry to %USERPROFILE%\.betteram\logs\avcf-probe.log.
//  - Exposes safe dynamic overlap & instant "Mix Now" controls over Apple's native dual-deck engine.
class AvcfOverlapController {
public:
    using LogCallback = std::function<void(const std::string&)>;

    explicit AvcfOverlapController(std::filesystem::path data_root = {}, LogCallback on_log = {});
    ~AvcfOverlapController();

    AvcfOverlapController(const AvcfOverlapController&) = delete;
    AvcfOverlapController& operator=(const AvcfOverlapController&) = delete;
    AvcfOverlapController(AvcfOverlapController&&) = delete;
    AvcfOverlapController& operator=(AvcfOverlapController&&) = delete;

    // Resolves exports, starts the non-blocking probe logger, and patches AMPLibraryAgent.exe's IAT.
    // Fails open cleanly (returns false without side effects) if AVFoundationCF.dll is not loaded.
    [[nodiscard]] bool install();

    // Atomically restores all patched IAT entries and flushes/stops the background probe logger.
    void uninstall();

    [[nodiscard]] bool is_installed() const noexcept;
    [[nodiscard]] bool has_active_queue_player() const noexcept;

    // Configures overlapped playback on the active queue player's current item AND attaches native
    // equal-power AVCFAudioMix volume ramps on itemA (1->0) and queued itemB (0->1) at most ONCE per itemA:
    //  - overlap_sec <= 0: clears advanceTime to kCMTimeInvalid & clears AudioMix only if previously attached.
    //  - overlap_sec > 0 : converts overlap duration into the ABSOLUTE itemA timestamp
    //    (duration - overlap_sec, clamped > cur_time) required by FigPlayerOverlap and logs readback.
    //  - force_reapply   : set true only on explicit user action (AutoMix toggle or style change).
    [[nodiscard]] bool set_next_overlap_seconds(
        double overlap_sec,
        double track_b_cue_in_sec = 0.0,
        bool force_reapply = false);

    // Triggers an immediate native dual-deck overlap with isolated per-item TapTransitionDsp:
    //  1. Verifies queue_depth >= 2 and checks whether itemB finished TAP_PREPARE.
    //  2. Uses a short lead-in (0.18s or beat-quantized [0.25..0.95]s) when itemB is prepared,
    //     or 1.40s when itemB is still loading so TAP_PREPARE completes cleanly before adv_ts.
    //  3. Arms forwardPlaybackEndTime, advanceTimeForOverlappedPlayback, and isolated itemA/itemB taps.
    [[nodiscard]] bool trigger_mix_now(
        double blend_sec,
        double track_b_cue_in_sec = 0.0,
        double requested_lead_in_sec = 0.0);

    // Updates the transition DSP parameters consumed whenever the next overlap arms on itemA/itemB.
    void set_transition_params(const AvcfTapTransitionParams& params) noexcept;

    // True during the brief pre-arm window [t_arm .. t_adv + 1.25s] when FigPlayerOverlap + Resampler2
    // can emit 400 Hz (mod480) sinc-impulse glitches on 44.1 kHz streams. Lock-free, safe from any thread.
    [[nodiscard]] bool is_in_prearm_deglitch_window() const noexcept;
    [[nodiscard]] static bool is_prearm_deglitch_window_active_global() noexcept;

    // True when isolated per-item MTMultitrackAudioProcessingTap callbacks are actively handling the overlap.
    [[nodiscard]] bool are_isolated_taps_handling_overlap() const noexcept;
    [[nodiscard]] static bool are_isolated_taps_handling_overlap_global() noexcept;

    // Polls whether a scheduled native FigPlayerOverlap transition is currently in progress.
    // Called on the 40 ms worker thread (never on the audio thread) to drive live UI meters & SHM status.
    [[nodiscard]] bool poll_native_overlap_progress(float& progress_out) noexcept;

    // Queries AVCFPlayerCanOverlapPlaybackBetweenPlayerItems(player, itemA, itemB) on the active queue.
    [[nodiscard]] bool can_overlap_current_pair() const noexcept;

    // Adjusts or queries playback rate on the active queue player via AVCFPlayerSetRate / AVCFPlayerGetRate.
    [[nodiscard]] bool set_player_rate(float rate);
    [[nodiscard]] float get_player_rate() const noexcept;

    // Directly wakes up a silent-start stalled CoreMedia/WMF pipeline inside AMPLibraryAgent.exe:
    // - allow_seek == false (Attempt 1): zero-seek 25 ms rate-edge kick (SetRate(0) -> 25ms -> SetRate(rate)),
    //   opening CoreMedia's WMF audio gate with ZERO Seek(0) and ZERO delayed TAP_REPREPARE cut!
    // - allow_seek == true (Attempt 2 last-resort fallback): SetRate(0) -> 60ms -> Seek -> 20ms -> SetRate(rate).
    [[nodiscard]] bool wakeup_silent_start(double seek_target_sec = 0.0, bool allow_seek = false);

    // Lock-free dual-point telemetry for the in-process Silent-Start Oracle inside AMPLibraryAgent.exe.
    [[nodiscard]] AvcfSilentStartTelemetry silent_start_telemetry() const noexcept;
    [[nodiscard]] bool is_lead_item_audible() const noexcept;
    void notify_lead_item_audible() noexcept;
    void log_probe_line(const std::string& line) const noexcept;

    // Queries or re-enforces Apple Music's in-app AVCFPlayer volume across track/WASAPI transitions
    // (fixes the Windows Apple Music bug where the next track blasts at 100% ignoring the volume slider).
    [[nodiscard]] float get_player_volume() const noexcept;
    [[nodiscard]] bool enforce_player_volume(bool force_nudge = true) noexcept;
    [[nodiscard]] bool consume_volume_reassert_request() noexcept;

    // Reads sub-millisecond CoreMedia playback position, duration, and live rate directly from
    // AVCFPlayerItemGetCurrentTime / AVCFPlayerItemGetDuration / AVCFPlayerGetRate (0 ms UI lag).
    [[nodiscard]] bool read_live_playback_clock(
        double& pos_sec_out,
        double& dur_sec_out,
        float& rate_out) const noexcept;

    // Pre-cues the next queued item (index 1 in AVCFQueuePlayerCopyCurrentItems) to cue_sec
    // using AVCFPlayerItemSeekToTimeWithTolerance (e.g. for dead-intro silence trimming).
    [[nodiscard]] bool cue_next_item_seconds(double cue_sec);

    // When enabled, hooked AVCFQueuePlayerCreateWithPlayerItemsAndOptions ensures
    // AVCFPlayerOptionKey_SupportsAdvanceTimeForOverlappedPlayback = kCFBooleanTrue.
    void set_force_overlap_option(bool enabled) noexcept;

    // Best-effort metadata extraction for Track A (index 0) or queued Track B (index 1).
    // Reads Apple common metadata, iTunes/QuickTime iTunNORM SoundCheck LUFS, genre, track#, BPM,
    // Dolby Atmos spatial status, tap channel count, and local file:// path when available.
    [[nodiscard]] AvcfQueuedTrackMeta copy_track_metadata(std::intptr_t queue_index) const;
    [[nodiscard]] AvcfQueuedTrackMeta copy_up_next_metadata() const;

    // Configures Apple's multichannel audio strategy on the active queue player (PreferStereo vs MatchDevice).
    // Safe no-op if unchanged or if the export is unavailable.
    void set_multichannel_prefer_stereo(bool prefer_stereo) noexcept;

    [[nodiscard]] AvcfProbeSnapshot snapshot() const noexcept;
    [[nodiscard]] const AvcfResolvedSymbols& symbols() const noexcept;

private:
    std::filesystem::path data_root_;
    LogCallback on_log_;
    bool installed_{false};
};

} // namespace betteram::runtime
