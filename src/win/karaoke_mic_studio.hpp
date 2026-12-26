#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace betteram::win {

struct KaraokeMicConfig {
    bool enabled{false};
    float mic_gain{1.0f};            // 0.0..2.0
    float reverb_wet{0.35f};         // 0.0..1.0 lush karaoke hall/plate reverb
    float echo_wet{0.15f};           // 0.0..0.6 subtle 160 ms vocal slapback echo
    float gate_threshold_db{-44.0f}; // suppresses keyboard/fan noise when not singing
    bool monitor_compression{true};  // 3:1 studio vocal compressor + 85 Hz HPF + warm 3.5 kHz presence lift

    [[nodiscard]] bool operator==(const KaraokeMicConfig&) const = default;
};

struct VocalPitchReading {
    float mic_level_db{-96.0f};
    float frequency_hz{0.0f};
    float cents_offset{0.0f}; // -50..+50
    float confidence{0.0f};   // 0..1
    std::string note_name{"--"};
    bool active{false};
};

// Maps a fundamental frequency in Hz to nearest equal-temperament note name (A4 = 440 Hz)
// and optional cents offset in [-50, +50]. Returns "--" for non-positive or non-finite inputs.
[[nodiscard]] std::string hz_to_note_name(float hz, float* cents_out = nullptr);

// Packs a short ASCII note name (e.g. "A4", "F#3", "--") into a 4-byte little-endian uint32_t
// suitable for lock-free atomic telemetry transport (defaults to "--" = 0x00002D2Du).
[[nodiscard]] std::uint32_t pack_note_name_u32(std::string_view note) noexcept;

// YIN CMNDF vocal pitch detector over 75 Hz - 1100 Hz with parabolic interpolation.
[[nodiscard]] VocalPitchReading detect_vocal_pitch_yin(
    const float* mono_samples,
    std::size_t count,
    std::uint32_t sample_rate_hz);

// Stateful studio vocal processor:
//   85 Hz 2nd-order Butterworth HPF
//   -> smooth attack/release noise gate with hysteresis
//   -> optional 3:1 soft-knee vocal compressor + +2.5 dB @ 3.5 kHz presence EQ
//   -> stereo 4-comb + 2-allpass Freeverb/Schroeder hall reverb
//   -> stereo 160 ms ping-pong vocal slapback echo
//   -> -1.0 dBFS soft-clip safety limiter
// All delay storage is pre-allocated in the constructor so prepare(), reset(),
// and process_mono_to_stereo() perform zero heap allocations and are safe on audio threads.
class KaraokeVocalChain {
public:
    KaraokeVocalChain();

    void prepare(std::uint32_t sample_rate_hz) noexcept;
    void reset() noexcept;

    void process_mono_to_stereo(
        const float* mono_in,
        float* stereo_out,
        std::size_t frames,
        const KaraokeMicConfig& cfg) noexcept;

    [[nodiscard]] std::uint32_t sample_rate_hz() const noexcept { return sample_rate_hz_; }

private:
    struct BiquadState {
        float b0{1.0f};
        float b1{0.0f};
        float b2{0.0f};
        float a1{0.0f};
        float a2{0.0f};
        float z1{0.0f};
        float z2{0.0f};

        void reset() noexcept {
            z1 = 0.0f;
            z2 = 0.0f;
        }

        [[nodiscard]] float process(float x) noexcept {
            const float y = b0 * x + z1;
            z1 = b1 * x - a1 * y + z2;
            z2 = b2 * x - a2 * y;
            if (z1 > -1e-24f && z1 < 1e-24f) {
                z1 = 0.0f;
            }
            if (z2 > -1e-24f && z2 < 1e-24f) {
                z2 = 0.0f;
            }
            return y;
        }
    };

    struct CombFilter {
        std::vector<float> buffer;
        std::size_t length{1};
        std::size_t index{0};
        float filter_store{0.0f};

        void clear() noexcept;
        [[nodiscard]] float process(float input, float feedback, float damp) noexcept;
    };

    struct AllpassFilter {
        std::vector<float> buffer;
        std::size_t length{1};
        std::size_t index{0};

        void clear() noexcept;
        [[nodiscard]] float process(float input) noexcept;
    };

    static constexpr std::size_t kNumCombs = 4U;
    static constexpr std::size_t kNumAllpasses = 2U;

    std::uint32_t sample_rate_hz_{48000U};

    // 85 Hz HPF & +2.5 dB @ 3.5 kHz presence EQ
    BiquadState hpf_{};
    BiquadState presence_eq_{};
    bool presence_eq_active_{true};

    // Noise gate state
    float gate_env_{0.0f};
    float gate_gain_{0.0f};
    std::uint32_t gate_hold_counter_{0U};
    std::uint32_t gate_hold_samples_{1200U};
    float gate_env_rel_coeff_{0.999f};
    float gate_gain_att_coeff_{0.8f};
    float gate_gain_rel_coeff_{0.999f};
    bool gate_open_{false};

    // 3:1 soft-knee compressor state
    float comp_env_{0.0f};
    float comp_att_coeff_{0.99f};
    float comp_rel_coeff_{0.999f};

    // Stereo Freeverb/Schroeder hall reverb (4 combs + 2 allpasses per channel)
    std::array<CombFilter, kNumCombs> combs_l_{};
    std::array<CombFilter, kNumCombs> combs_r_{};
    std::array<AllpassFilter, kNumAllpasses> allpasses_l_{};
    std::array<AllpassFilter, kNumAllpasses> allpasses_r_{};

    // Stereo 160 ms ping-pong vocal slapback echo
    std::vector<float> echo_buf_l_;
    std::vector<float> echo_buf_r_;
    std::size_t echo_length_{7680U};
    std::size_t echo_index_{0U};
    float echo_lp_l_{0.0f};
    float echo_lp_r_{0.0f};
    float echo_lp_coeff_{0.45f};
};

// Dedicated WASAPI Shared-Mode Capture studio with live YIN pitch tracking
// and a 100% lock-free audio-thread mixer into stereo/multichannel output.
class KaraokeMicStudio {
public:
    KaraokeMicStudio();
    ~KaraokeMicStudio();

    KaraokeMicStudio(const KaraokeMicStudio&) = delete;
    KaraokeMicStudio& operator=(const KaraokeMicStudio&) = delete;
    KaraokeMicStudio(KaraokeMicStudio&&) = delete;
    KaraokeMicStudio& operator=(KaraokeMicStudio&&) = delete;

    // Updates mic/DSP configuration. Opens the Windows capture device ONLY when cfg.enabled == true,
    // and immediately stops capture & releases the microphone when cfg.enabled == false.
    void set_config(const KaraokeMicConfig& cfg);

    [[nodiscard]] KaraokeMicConfig get_config() const;

    // Stops microphone capture immediately and joins the capture thread.
    void stop();

    [[nodiscard]] bool is_capturing() const noexcept;

    // 100% lock-free, zero-allocation audio-thread mixer.
    // Reads captured mono samples, processes them through KaraokeVocalChain,
    // and adds wet+dry stereo signal into channels 0 & 1 of interleaved_out
    // (leaving Atmos LFE ch 3 and surround/height channels untouched).
    void mix_into_output_f32(
        float* interleaved_out,
        std::size_t frames,
        std::uint32_t channels,
        std::uint32_t sample_rate_hz) noexcept;

    [[nodiscard]] VocalPitchReading get_pitch_reading() const;
    [[nodiscard]] std::string get_mic_status_text() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace betteram::win
