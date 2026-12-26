#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace betteram::core {

// Unified catalog of 60 Playback & Effects modules across 3 execution engines:
//   - Engine A (0..31):  Real-time WASAPI Audio DSP inside PlaybackEffectsRack
//   - Engine B (32..45): Playback Automation, Timers, Speed & Ear Safety
//   - Engine C (46..59): Visual, MiniPlayer & Layout Effects
// All 60 IDs fit inside a single lock-free std::uint64_t bitmask (1ULL << id).
enum class PlaybackEffectId : std::uint32_t {
    // Engine A: Real-time WASAPI Audio DSP (32 effects)
    VinylWarmth = 0,
    LateNightWhisper = 1,
    TapeSaturation = 2,
    ConcertHall = 3,
    IntimateClub = 4,
    CathedralWash = 5,
    Wide3dStage = 6,
    Orbit8dAudio = 7,
    HaasDepth = 8,
    MonoSingleEar = 9,
    SubBassSynth = 10,
    BassTightener = 11,
    VocalSpotlight = 12,
    KaraokeVocalCut = 13,
    EarFatigueShield = 14,
    CrystalAirExciter = 15,
    AutoLoudnessLevel = 16,
    PunchTransient = 17,
    LofiVintageRadio = 18,
    CassetteWowFlutter = 19,
    VinylCrackleBed = 20,
    UnderwaterMuffle = 21,
    ChorusShimmer = 22,
    DubEchoSpace = 23,
    BrownNoiseFocus = 24,
    RainAmbienceBed = 25,
    SlowedReverbFx = 26,
    NightcoreEnergyFx = 27,
    VaporwaveDreamFx = 28,
    TelephoneWalkieFx = 29,
    BinauralSpeakerSim = 30,
    SoftClipMaximizer = 31,

    // Engine B: Playback Automation & Timers (14 effects)
    SilentStartFix = 32,
    Automix = 33,
    FocusFlowTimer = 34,
    SmartIntroSkip = 35,
    SleepFade = 36,
    StopAfterSong = 37,
    SpeedChill90 = 38,
    SpeedStudy95 = 39,
    SpeedBrisk110 = 40,
    SpeedWorkout125 = 41,
    SkipShortSkits = 42,
    FadeInStarts = 43,
    SafeVolumeCap = 44,
    QuickSleep10m = 45,

    // Engine C: Visual & Layout Effects (13 effects — MiniPlayer theming is always-on with themes)
    KineticLyrics = 46,
    OpticalGlass = 47,
    PaperGrain = 48,
    SignalMonitor = 49,
    CompactSidebar = 50,
    FloatingPillBar = 51,
    BigNowPlayingTitle = 52,
    AccentPlayGlow = 53,
    ZenFocusMode = 54,
    SharpStudioCorners = 55,
    UltraRoundCorners = 56,
    HighContrastText = 57,
    LiveBeatBar = 58,
};

inline constexpr std::uint32_t kPlaybackEffectCount = 59u;
inline constexpr std::uint32_t kAudioDspEffectCount = 32u;

[[nodiscard]] constexpr std::uint64_t playback_effect_bit(PlaybackEffectId id) noexcept {
    const auto idx = static_cast<std::uint32_t>(id);
    return (idx < 64u) ? (1ULL << idx) : 0ULL;
}

[[nodiscard]] constexpr bool has_playback_effect(std::uint64_t mask, PlaybackEffectId id) noexcept {
    return (mask & playback_effect_bit(id)) != 0ULL;
}

// Bitmask covering all 32 Engine A Audio DSP effects plus SafeVolumeCap (-6 dBFS ear-protection limiter).
inline constexpr std::uint64_t kAudioDspEffectsMask =
    ((1ULL << kAudioDspEffectCount) - 1ULL) | playback_effect_bit(PlaybackEffectId::SafeVolumeCap);

struct PlaybackEffectMeta {
    PlaybackEffectId id{PlaybackEffectId::VinylWarmth};
    std::string key;
    std::string name;
    std::string group;
    std::string kind_label;
    std::string description;
    std::string active_feedback;
    std::string tag;
    bool is_audio_dsp{false};
    bool is_playback_auto{false};
    bool is_visual_fx{false};
    float playback_rate_override{0.0f};
};

// Unified built-in catalog of all 60 Playback & Effects modules.
[[nodiscard]] const std::vector<PlaybackEffectMeta>& builtin_playback_effects();

// Lookup helpers (key match is exact lowercase slug, e.g. "vinyl-warmth").
[[nodiscard]] std::optional<PlaybackEffectId> find_playback_effect_by_key(std::string_view key);
[[nodiscard]] const PlaybackEffectMeta* find_playback_effect_meta(PlaybackEffectId id) noexcept;

// Resolves the effective playback speed multiplier from an enabled bitmask (returns 1.0f if none active).
[[nodiscard]] float resolve_playback_rate_override(std::uint64_t mask) noexcept;

// High-level studio audio configuration for BetterAM Sing (Karaoke / Vocal Isolate)
// and ITU-R BS.1770 K-weighted Atmos Loudness Leveler.
// Defaults are all disabled so existing callers remain 100% bit-exact passthrough.
struct PlaybackEffectsConfig {
    bool sing_karaoke_enabled{false};
    float sing_vocal_level{0.15f};      // 0.0 = max vocal removal, 1.0 = original vocals
    bool sing_vocal_isolate{false};     // true = acapella/vocal-only monitor mode
    bool atmos_leveler_enabled{false};  // true = ITU-R BS.1770 K-weighted -14 LUFS auto-leveler
};

// Zero-RT-allocation, NaN-safe, click-free real-time Audio Effects Rack.
// - Call prepare(sample_rate_hz, channels) off the audio thread to pre-allocate all delay lines and
//   compile filter coefficients.
// - Call set_enabled_mask(mask) from any thread (lock-free atomic); toggling effects smoothly
//   crossfades wet envelopes so switching produces zero clicks or pops.
// - Call process_interleaved_f32() on the real-time WASAPI audio thread: performs ZERO heap
//   allocations and returns immediately (100% bit-exact zero-write) when mask == 0 and all wet
//   envelopes have settled to 0.
class PlaybackEffectsRack {
public:
    PlaybackEffectsRack() noexcept;
    ~PlaybackEffectsRack() = default;

    PlaybackEffectsRack(const PlaybackEffectsRack&) = delete;
    PlaybackEffectsRack& operator=(const PlaybackEffectsRack&) = delete;
    PlaybackEffectsRack(PlaybackEffectsRack&&) = delete;
    PlaybackEffectsRack& operator=(PlaybackEffectsRack&&) = delete;

    // Pre-allocates all delay/reverb buffers and compiles sample-rate-dependent coefficients.
    // Call off the real-time audio thread whenever stream format changes.
    void prepare(double sample_rate_hz, std::uint32_t channels);

    // Clears filter states, delay lines, and wet envelopes with ZERO heap allocations.
    void reset() noexcept;

    // Lock-free update of the active effect bitmask (smoothly crossfaded inside process_interleaved_f32).
    void set_enabled_mask(std::uint64_t mask) noexcept;

    // Lock-free update/read of BetterAM Sing + Atmos Loudness Leveler configuration.
    void set_config(const PlaybackEffectsConfig& cfg) noexcept;
    [[nodiscard]] PlaybackEffectsConfig config() const noexcept;

    // REAL-TIME AUDIO CALLBACK: zero allocations, zero locks, NaN/Inf-safe, click-free.
    void process_interleaved_f32(float* pcm, std::uint32_t channels, std::size_t frames) noexcept;

    [[nodiscard]] std::uint64_t enabled_mask() const noexcept {
        return enabled_mask_.load(std::memory_order_acquire);
    }
    [[nodiscard]] double sample_rate_hz() const noexcept { return sample_rate_hz_; }
    [[nodiscard]] std::uint32_t channels() const noexcept { return channels_; }
    [[nodiscard]] bool is_prepared() const noexcept { return prepared_; }
    [[nodiscard]] bool is_bypassed() const noexcept {
        const bool cfg_active =
            cfg_sing_karaoke_enabled_.load(std::memory_order_acquire) ||
            cfg_sing_vocal_isolate_.load(std::memory_order_acquire) ||
            cfg_atmos_leveler_enabled_.load(std::memory_order_acquire);
        return (enabled_mask_.load(std::memory_order_acquire) & kAudioDspEffectsMask) == 0ULL &&
               !cfg_active &&
               !any_wet_nonzero_;
    }

private:
    static constexpr std::size_t kWetSlotCount = 35u; // 0..31 Engine A Audio DSP, 32 SafeVolumeCap, 33 Sing, 34 AtmosLeveler
    static constexpr std::size_t kSafeCapSlot = 32u;
    static constexpr std::size_t kSingSlot = 33u;
    static constexpr std::size_t kAtmosLevelerSlot = 34u;
    static constexpr std::size_t kMaxAtmosChannels = 16u;

    struct Biquad {
        double b0{1.0}, b1{0.0}, b2{0.0};
        double a1{0.0}, a2{0.0};
        double z1{0.0}, z2{0.0};

        void reset() noexcept {
            z1 = 0.0;
            z2 = 0.0;
        }
        void set_lowpass(double freq_hz, double fs, double q = 0.7071067811865476) noexcept;
        void set_highpass(double freq_hz, double fs, double q = 0.7071067811865476) noexcept;
        void set_bandpass(double freq_hz, double fs, double q = 0.7071067811865476) noexcept;
        void set_peaking(double freq_hz, double fs, double q, double gain_db) noexcept;
        void set_lowshelf(double freq_hz, double fs, double q, double gain_db) noexcept;
        void set_highshelf(double freq_hz, double fs, double q, double gain_db) noexcept;
        void set_allpass(double freq_hz, double fs, double q = 0.7071067811865476) noexcept;

        [[nodiscard]] float tick(float x) noexcept {
            const double in = static_cast<double>(x);
            const double y = b0 * in + z1;
            double nz1 = b1 * in - a1 * y + z2;
            double nz2 = b2 * in - a2 * y;
            z1 = (nz1 > -1e-24 && nz1 < 1e-24) ? 0.0 : nz1;
            z2 = (nz2 > -1e-24 && nz2 < 1e-24) ? 0.0 : nz2;
            return static_cast<float>(y);
        }
    };

    struct StereoBiquad {
        Biquad l{};
        Biquad r{};

        void reset() noexcept {
            l.reset();
            r.reset();
        }
        void set_lowpass(double f, double fs, double q = 0.7071067811865476) noexcept {
            l.set_lowpass(f, fs, q);
            r.set_lowpass(f, fs, q);
        }
        void set_highpass(double f, double fs, double q = 0.7071067811865476) noexcept {
            l.set_highpass(f, fs, q);
            r.set_highpass(f, fs, q);
        }
        void set_bandpass(double f, double fs, double q = 0.7071067811865476) noexcept {
            l.set_bandpass(f, fs, q);
            r.set_bandpass(f, fs, q);
        }
        void set_peaking(double f, double fs, double q, double g) noexcept {
            l.set_peaking(f, fs, q, g);
            r.set_peaking(f, fs, q, g);
        }
        void set_lowshelf(double f, double fs, double q, double g) noexcept {
            l.set_lowshelf(f, fs, q, g);
            r.set_lowshelf(f, fs, q, g);
        }
        void set_highshelf(double f, double fs, double q, double g) noexcept {
            l.set_highshelf(f, fs, q, g);
            r.set_highshelf(f, fs, q, g);
        }
        void set_allpass(double f, double fs, double q = 0.7071067811865476) noexcept {
            l.set_allpass(f, fs, q);
            r.set_allpass(f, fs, q);
        }
    };

    // Phase-coherent 3-band Linkwitz-Riley 4th-order (24 dB/oct) crossover.
    // low + mid + air sums with exact unity magnitude (allpass sum, 0.0 dB ripple).
    struct LR4BandSplit {
        Biquad lp1_a{};
        Biquad lp1_b{};
        Biquad hp1_a{};
        Biquad hp1_b{};
        Biquad lp2_a{};
        Biquad lp2_b{};
        Biquad hp2_a{};
        Biquad hp2_b{};
        Biquad low_phase_ap{};

        void configure(double f_low_hz, double f_high_hz, double fs) noexcept;
        void reset() noexcept;
        void split(float x, float& low, float& mid, float& air) noexcept;
    };

    struct DelayView {
        std::size_t offset{0};
        std::size_t length{1};
        std::size_t idx{0};
        float lp_state{0.0f};
    };

    struct ReverbTank {
        static constexpr std::size_t kNumCombs = 4u;
        static constexpr std::size_t kNumAllpass = 2u;

        std::vector<float> storage;
        std::array<DelayView, kNumCombs> comb_l{};
        std::array<DelayView, kNumCombs> comb_r{};
        std::array<DelayView, kNumAllpass> ap_l{};
        std::array<DelayView, kNumAllpass> ap_r{};
        float feedback{0.82f};
        float damp{0.35f};
        StereoBiquad pre_hp{};
        StereoBiquad pre_lp{};

        void prepare(double fs,
                     const std::array<double, kNumCombs>& comb_ms,
                     const std::array<double, kNumAllpass>& ap_ms,
                     double stereo_spread_ms,
                     float fb,
                     float damping,
                     double hp_hz,
                     double lp_hz);
        void reset() noexcept;
        void process(float in_l, float in_r, float& out_l, float& out_r) noexcept;
    };

    struct ModDelayStereo {
        std::vector<float> buf_l;
        std::vector<float> buf_r;
        std::size_t cap{1};
        std::size_t write_idx{0};

        void prepare(double fs, double max_ms);
        void reset() noexcept;
        void write(float l, float r) noexcept;
        void read_frac(float delay_samples_l, float delay_samples_r, float& out_l, float& out_r) const noexcept;
    };

    struct XorShift32 {
        std::uint32_t state{0x12345678u};

        [[nodiscard]] std::uint32_t next_u32() noexcept {
            std::uint32_t x = state;
            x ^= x << 13;
            x ^= x >> 17;
            x ^= x << 5;
            state = x;
            return x;
        }
        [[nodiscard]] float next_bipolar() noexcept {
            return (static_cast<float>(next_u32() >> 8) * (1.0f / 8388608.0f)) - 1.0f;
        }
        [[nodiscard]] float next_unipolar() noexcept {
            return static_cast<float>(next_u32() >> 8) * (1.0f / 16777216.0f);
        }
    };

    void configure_filters(double fs) noexcept;
    static float soft_clip_master(float x) noexcept;
    static float sanitize(float x) noexcept;

    double sample_rate_hz_{48000.0};
    std::uint32_t channels_{2u};
    bool prepared_{false};

    std::atomic<std::uint64_t> enabled_mask_{0ULL};
    std::atomic<bool> cfg_sing_karaoke_enabled_{false};
    std::atomic<float> cfg_sing_vocal_level_{0.15f};
    std::atomic<bool> cfg_sing_vocal_isolate_{false};
    std::atomic<bool> cfg_atmos_leveler_enabled_{false};
    std::array<float, kWetSlotCount> wet_{};
    float wet_step_{0.0012f}; // ~17 ms linear ramp at 48 kHz
    bool any_wet_nonzero_{false};

    // 0: VinylWarmth
    StereoBiquad vinyl_low_{};
    StereoBiquad vinyl_air_{};
    StereoBiquad vinyl_dc_{};

    // 1: LateNightWhisper
    StereoBiquad night_low_{};
    StereoBiquad night_high_{};
    float night_env_{0.0f};
    float night_gain_{1.0f};
    float night_att_{0.01f};
    float night_rel_{0.001f};

    // 2: TapeSaturation
    StereoBiquad tape_bump_{};
    StereoBiquad tape_hf_{};
    StereoBiquad tape_dc_{};

    // 3: ConcertHall, 5: CathedralWash, 26: SlowedReverbFx
    ReverbTank hall_reverb_{};
    ReverbTank cathedral_reverb_{};
    ReverbTank slowed_reverb_{};
    StereoBiquad slowed_warm_{};

    // 4: IntimateClub (early reflections + tight diffusion)
    std::vector<float> club_buf_l_;
    std::vector<float> club_buf_r_;
    std::size_t club_cap_{1};
    std::size_t club_write_{0};
    std::array<std::size_t, 6> club_taps_l_{};
    std::array<std::size_t, 6> club_taps_r_{};
    StereoBiquad club_lp_{};

    // 6: Wide3dStage
    StereoBiquad wide_lp_{};
    StereoBiquad wide_hp_{};

    // 7: Orbit8dAudio
    double orbit_phase_{0.0};
    double orbit_inc_{0.0};
    StereoBiquad orbit_rear_lp_{};
    std::vector<float> orbit_room_l_;
    std::vector<float> orbit_room_r_;
    std::size_t orbit_room_cap_{1};
    std::size_t orbit_room_write_{0};

    // 8: HaasDepth
    StereoBiquad haas_lp_{};
    StereoBiquad haas_hp_{};
    std::vector<float> haas_buf_r_;
    std::size_t haas_cap_{1};
    std::size_t haas_write_{0};
    std::size_t haas_delay_samples_{528};

    // 10: SubBassSynth
    StereoBiquad sub_shelf_{};
    StereoBiquad sub_extract_lp_{};
    StereoBiquad sub_guard_hp_{};

    // 11: BassTightener
    StereoBiquad tight_hp_{};
    StereoBiquad tight_kick_{};
    StereoBiquad tight_mud_{};

    // 12: VocalSpotlight
    Biquad vocal_mid_presence_{};
    Biquad vocal_mid_clarity_{};

    // 13: KaraokeVocalCut
    Biquad karaoke_hp_{};
    Biquad karaoke_lp_{};

    // 14: EarFatigueShield
    StereoBiquad fatigue_cut1_{};
    StereoBiquad fatigue_cut2_{};
    StereoBiquad fatigue_shelf_{};

    // 15: CrystalAirExciter
    StereoBiquad air_hp_{};
    StereoBiquad air_shelf_{};

    // 16: AutoLoudnessLevel
    float agc_rms_sq_{0.025f};
    float agc_gain_{1.0f};
    float agc_att_{0.001f};
    float agc_rel_{0.0001f};
    float agc_slew_{0.0005f};

    // 17: PunchTransient
    float trans_fast_{0.0f};
    float trans_slow_{0.0f};
    float trans_fast_att_{0.05f};
    float trans_fast_rel_{0.002f};
    float trans_slow_att_{0.002f};
    float trans_slow_rel_{0.0003f};
    StereoBiquad punch_low_{};
    StereoBiquad punch_snap_{};

    // 18: LofiVintageRadio
    StereoBiquad lofi_hp_{};
    StereoBiquad lofi_lp_{};
    StereoBiquad lofi_nose_{};

    // 19: CassetteWowFlutter
    ModDelayStereo cassette_delay_{};
    double wow_phase_{0.0};
    double wow_inc_{0.0};
    double flutter_phase_{0.0};
    double flutter_inc_{0.0};
    StereoBiquad cassette_lp_{};
    StereoBiquad cassette_warm_{};

    // 20: VinylCrackleBed
    XorShift32 crackle_rng_{0xA531C9E7u};
    StereoBiquad crackle_bp_{};
    StereoBiquad crackle_hiss_lp_{};
    float crackle_pop_env_l_{0.0f};
    float crackle_pop_env_r_{0.0f};

    // 21: UnderwaterMuffle
    StereoBiquad muffle_lp1_{};
    StereoBiquad muffle_lp2_{};

    // 22: ChorusShimmer
    ModDelayStereo chorus_delay_{};
    double chorus_phase1_{0.0};
    double chorus_phase2_{0.0};
    double chorus_inc1_{0.0};
    double chorus_inc2_{0.0};
    float chorus_fb_l_{0.0f};
    float chorus_fb_r_{0.0f};

    // 23: DubEchoSpace
    std::vector<float> dub_buf_l_;
    std::vector<float> dub_buf_r_;
    std::size_t dub_cap_{1};
    std::size_t dub_write_{0};
    std::size_t dub_delay_l_{18000};
    std::size_t dub_delay_r_{24000};
    StereoBiquad dub_fb_lp_{};
    StereoBiquad dub_fb_hp_{};

    // 24: BrownNoiseFocus
    XorShift32 brown_rng_{0x5B7D21A3u};
    float brown_state_l_{0.0f};
    float brown_state_r_{0.0f};
    StereoBiquad brown_hp_{};
    StereoBiquad brown_lp_{};

    // 25: RainAmbienceBed
    XorShift32 rain_rng_{0x91E43C6Bu};
    StereoBiquad rain_sheet_hp_{};
    StereoBiquad rain_sheet_lp_{};
    StereoBiquad rain_drop_bp_{};
    double rain_swell_phase_{0.0};
    double rain_swell_inc_{0.0};

    // 27: NightcoreEnergyFx
    StereoBiquad nightcore_air_{};
    StereoBiquad nightcore_presence_{};
    StereoBiquad nightcore_punch_{};
    StereoBiquad nightcore_hp_{};

    // 28: VaporwaveDreamFx
    ModDelayStereo vapor_delay_{};
    double vapor_phase_{0.0};
    double vapor_inc_{0.0};
    StereoBiquad vapor_lp_{};
    StereoBiquad vapor_warm_{};

    // 29: TelephoneWalkieFx
    StereoBiquad phone_hp1_{};
    StereoBiquad phone_hp2_{};
    StereoBiquad phone_lp1_{};
    StereoBiquad phone_lp2_{};
    StereoBiquad phone_nose_{};

    // 30: BinauralSpeakerSim
    StereoBiquad bs2b_cross_lp_{};
    StereoBiquad bs2b_direct_hs_{};
    std::vector<float> bs2b_itd_l_;
    std::vector<float> bs2b_itd_r_;
    std::size_t bs2b_cap_{1};
    std::size_t bs2b_write_{0};
    std::size_t bs2b_delay_samples_{12};

    // 44: SafeVolumeCap (-6 dBFS ear-safe limiter)
    float safe_cap_gain_{1.0f};
    float safe_cap_att_{0.1f};
    float safe_cap_rel_{0.001f};

    // Studio BetterAM Sing (3-band LR4 phase-coherent Karaoke / Vocal Isolate + Atmos center)
    LR4BandSplit sing_split_l_{};
    LR4BandSplit sing_split_r_{};
    LR4BandSplit sing_split_c_{}; // Multichannel center (ch 2) 3-band split
    float sing_pow_l_{0.0f};
    float sing_pow_r_{0.0f};
    float sing_cross_lr_{0.0f};
    float sing_coh_{0.0f};
    float sing_balance_{1.0f};
    float sing_pow_coeff_{0.003f};
    float sing_coh_att_{0.003f};
    float sing_coh_rel_{0.0005f};
    float sing_vocal_level_smooth_{0.15f};
    float sing_param_slew_{0.002f};
    std::vector<float> sing_amb_buf_l_;
    std::vector<float> sing_amb_buf_r_;
    std::size_t sing_amb_cap_{1};
    std::size_t sing_amb_write_{0};
    std::size_t sing_amb_delay_l_{336};
    std::size_t sing_amb_delay_r_{528};
    StereoBiquad sing_amb_lp_{};

    // ITU-R BS.1770 K-weighted Atmos Loudness Leveler (-14 LUFS target, -48 dBFS gate, -0.5 dBFS ceiling)
    std::array<Biquad, kMaxAtmosChannels> atmos_k_shelf_{};
    std::array<Biquad, kMaxAtmosChannels> atmos_k_hp_{};
    float atmos_k_power_{0.0f};
    float atmos_gain_{1.0f};
    float atmos_rms_coeff_{0.00005f};
    float atmos_att_{0.0002f};
    float atmos_rel_{0.00006f};
};

} // namespace betteram::core
