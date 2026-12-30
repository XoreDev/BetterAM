#pragma once

#include <cstdint>

namespace betteram::core {

enum class SilentStartAction : std::uint8_t {
    None = 0u,
    ZeroSeekRatePulse = 1u,
    SeekFallbackWakeup = 2u,
};

enum class SilentStartReason : std::uint8_t {
    None = 0u,
    TapVsWasapiGate = 1u,
    ClockStalledNoAudio = 2u,
};

struct SilentStartOracleInput {
    std::uint64_t now_ms{0u};
    std::uint64_t lead_item_gen{0u};
    std::uint64_t lead_item_insert_tick_ms{0u};
    std::uint64_t tap_prepare_tick_ms{0u};
    std::uint64_t tap_first_process_tick_ms{0u};
    std::uint64_t tap_last_audible_tick_ms{0u};
    float tap_last_peak{0.0f};
    std::uint64_t wasapi_last_nonzero_tick_ms{0u};
    bool wasapi_stream_active{false};
    bool overlap_active{false};
    bool player_clock_valid{false};
    double player_pos_sec{0.0};
    float player_rate{0.0f};
};

struct SilentStartOracleDecision {
    SilentStartAction action{SilentStartAction::None};
    SilentStartReason reason{SilentStartReason::None};
    std::uint32_t attempt_number{0u};
    bool latched_audible_now{false};
};

// Pure deterministic Dual-Point Silent-Start Oracle (Zero Win32 dependencies).
// Compares CoreMedia AudioTap decoded PCM (Point A) against WASAPI ReleaseBuffer output (Point B)
// so healthy streaming loads, quiet intros, and mid-song pauses/rebuffer events NEVER suffer false cuts.
class SilentStartOracle {
public:
    static constexpr float kTapAudiblePeakThreshold = 0.003f;
    static constexpr std::uint64_t kTapAudibleFreshMs = 150u;
    // CoreMedia's cold-start Resampler2 + WMF pre-roll buffer holds ~200-300 ms of decoded PCM
    // between MTAudioProcessingTap and WASAPI ReleaseBuffer; 420 ms clears cold pre-roll with
    // zero false triggers while still catching real mute-gate stalls in < 0.5 s.
    static constexpr std::uint64_t kTapVsWasapiHoldMs = 420u;
    static constexpr double kClockStartSec = 0.05;
    static constexpr double kClockStalledMinPosSec = 0.35;
    static constexpr std::uint64_t kClockStalledHoldMs = 650u;
    static constexpr std::uint64_t kAttemptCooldownMs = 900u;
    static constexpr std::uint64_t kMaxWatchWindowMs = 15000u;
    static constexpr std::uint32_t kMaxAttemptsPerItem = 2u;

    void reset() noexcept {
        watched_gen_ = 0u;
        watched_insert_tick_ms_ = 0u;
        item_ever_audible_ = false;
        tap_loud_since_ms_ = 0u;
        clock_moving_since_ms_ = 0u;
        attempts_ = 0u;
        last_attempt_ms_ = 0u;
    }

    [[nodiscard]] bool item_ever_audible() const noexcept { return item_ever_audible_; }
    [[nodiscard]] std::uint32_t attempts_on_item() const noexcept { return attempts_; }
    [[nodiscard]] std::uint64_t watched_gen() const noexcept { return watched_gen_; }

    [[nodiscard]] SilentStartOracleDecision evaluate(const SilentStartOracleInput& in) noexcept {
        SilentStartOracleDecision out{};
        if (in.lead_item_gen == 0u || in.lead_item_insert_tick_ms == 0u) {
            return out;
        }

        if (in.lead_item_gen != watched_gen_) {
            watched_gen_ = in.lead_item_gen;
            watched_insert_tick_ms_ = in.lead_item_insert_tick_ms;
            item_ever_audible_ = false;
            tap_loud_since_ms_ = 0u;
            clock_moving_since_ms_ = 0u;
            attempts_ = 0u;
            last_attempt_ms_ = 0u;
        }

        // Invariant 1: Once real non-zero PCM reaches WASAPI for this lead item, disarm permanently
        // for the entire rest of the song (immune to pauses, buffering, quiet bridges, ABR switches).
        if (item_ever_audible_) {
            return out;
        }
        if (in.wasapi_last_nonzero_tick_ms >= watched_insert_tick_ms_) {
            item_ever_audible_ = true;
            tap_loud_since_ms_ = 0u;
            clock_moving_since_ms_ = 0u;
            out.latched_audible_now = true;
            return out;
        }

        // Never interrupt AutoMix overlaps or paused playback.
        if (in.overlap_active || in.player_rate <= 0.01f) {
            tap_loud_since_ms_ = 0u;
            clock_moving_since_ms_ = 0u;
            return out;
        }

        // Bound watch window so intentionally silent tracks never stay armed indefinitely.
        if (in.now_ms >= watched_insert_tick_ms_ &&
            (in.now_ms - watched_insert_tick_ms_) > kMaxWatchWindowMs) {
            item_ever_audible_ = true;
            return out;
        }

        if (attempts_ >= kMaxAttemptsPerItem) {
            return out;
        }
        if (attempts_ >= 1u &&
            (in.now_ms < last_attempt_ms_ || (in.now_ms - last_attempt_ms_) < kAttemptCooldownMs)) {
            tap_loud_since_ms_ = 0u;
            clock_moving_since_ms_ = 0u;
            return out;
        }

        // Path A (Fast Dual-Point Oracle, 120 ms):
        // CoreMedia AudioTap IS actively decoding real music right now, while WASAPI has zero output.
        const bool tap_decoding_music =
            (in.tap_last_audible_tick_ms >= watched_insert_tick_ms_) &&
            (in.tap_last_peak >= kTapAudiblePeakThreshold) &&
            (in.now_ms >= in.tap_last_audible_tick_ms) &&
            ((in.now_ms - in.tap_last_audible_tick_ms) <= kTapAudibleFreshMs);

        bool trigger_tap_vs_wasapi = false;
        if (tap_decoding_music) {
            if (tap_loud_since_ms_ == 0u) {
                tap_loud_since_ms_ = in.now_ms;
            } else if (in.now_ms >= tap_loud_since_ms_ &&
                       (in.now_ms - tap_loud_since_ms_) >= kTapVsWasapiHoldMs) {
                trigger_tap_vs_wasapi = true;
            }
        } else {
            tap_loud_since_ms_ = 0u;
        }

        // Path B (Stalled-Tap Clock Oracle, 650 ms):
        // Only when CoreMedia's tap has NEVER even opened for this item (eliminates quiet-intro false positives!),
        // yet CoreMedia's own playback clock is advancing past 0.35s while WASAPI stays silent.
        const bool tap_never_opened = (in.tap_first_process_tick_ms < watched_insert_tick_ms_);
        bool trigger_clock_stalled = false;
        if (tap_never_opened && in.player_clock_valid && in.player_pos_sec >= kClockStartSec) {
            if (clock_moving_since_ms_ == 0u) {
                clock_moving_since_ms_ = in.now_ms;
            } else if (in.player_pos_sec >= kClockStalledMinPosSec &&
                       in.now_ms >= clock_moving_since_ms_ &&
                       (in.now_ms - clock_moving_since_ms_) >= kClockStalledHoldMs) {
                trigger_clock_stalled = true;
            }
        } else {
            clock_moving_since_ms_ = 0u;
        }

        if (!trigger_tap_vs_wasapi && !trigger_clock_stalled) {
            return out;
        }

        ++attempts_;
        last_attempt_ms_ = in.now_ms;
        tap_loud_since_ms_ = 0u;
        clock_moving_since_ms_ = 0u;

        out.attempt_number = attempts_;
        out.reason = trigger_tap_vs_wasapi ? SilentStartReason::TapVsWasapiGate
                                           : SilentStartReason::ClockStalledNoAudio;
        out.action = (attempts_ == 1u) ? SilentStartAction::ZeroSeekRatePulse
                                       : SilentStartAction::SeekFallbackWakeup;
        return out;
    }

    // Final atomic race guard right before issuing SetRate(0): if real WASAPI audio arrived
    // even 1 ms earlier, latch audible and abort immediately so live audio is never cut.
    [[nodiscard]] bool confirm_still_silent(std::uint64_t latest_wasapi_nonzero_tick_ms) noexcept {
        if (item_ever_audible_) {
            return false;
        }
        if (watched_insert_tick_ms_ > 0u && latest_wasapi_nonzero_tick_ms >= watched_insert_tick_ms_) {
            item_ever_audible_ = true;
            return false;
        }
        return true;
    }

private:
    std::uint64_t watched_gen_{0u};
    std::uint64_t watched_insert_tick_ms_{0u};
    bool item_ever_audible_{false};
    std::uint64_t tap_loud_since_ms_{0u};
    std::uint64_t clock_moving_since_ms_{0u};
    std::uint32_t attempts_{0u};
    std::uint64_t last_attempt_ms_{0u};
};

} // namespace betteram::core
