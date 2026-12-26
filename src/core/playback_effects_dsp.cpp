#include "betteram/core/playback_effects_dsp.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>

namespace betteram::core {

namespace {

constexpr double kPi = std::numbers::pi_v<double>;
constexpr double kTwoPi = 2.0 * std::numbers::pi_v<double>;

inline float flush_denormal(float x) noexcept {
    return (x > -1e-20f && x < 1e-20f) ? 0.0f : x;
}

inline double clamp_freq(double freq_hz, double fs) noexcept {
    const double safe_fs = std::clamp(fs, 8000.0, 384000.0);
    return std::clamp(freq_hz, 10.0, safe_fs * 0.45);
}

inline float lerp_f(float a, float b, float t) noexcept {
    return a + (b - a) * t;
}

inline float time_const_coeff(double time_sec, double fs) noexcept {
    if (time_sec <= 1e-6 || fs <= 0.0) {
        return 1.0f;
    }
    return static_cast<float>(1.0 - std::exp(-1.0 / (time_sec * fs)));
}

inline float safe_cap_clip(float x) noexcept {
    // Smooth C1 knee starting at 0.460f, strictly bounded below 0.501187f (-6.0 dBFS).
    constexpr float kKnee = 0.460f;
    constexpr float kRange = 0.041f;
    const float ax = std::abs(x);
    if (ax <= kKnee) {
        return x;
    }
    const float out = kKnee + kRange * std::tanh((ax - kKnee) / kRange);
    return std::copysign(out, x);
}

inline float atmos_peak_limit(float x) noexcept {
    // Smooth C1 soft-knee true-peak safety limiter at -0.50 dBFS (0.944061f).
    constexpr float kKnee = 0.860f;
    constexpr float kRange = 0.084f; // Asymptotic ceiling = 0.944f <= -0.50 dBFS
    const float ax = std::abs(x);
    if (ax <= kKnee) {
        return x;
    }
    const float out = kKnee + kRange * std::tanh((ax - kKnee) / kRange);
    return std::copysign(out, x);
}

} // namespace

// ============================================================================
// Unified 60-Effect Catalog (Engine A: 32 Audio DSP, Engine B: 14 Playback Auto,
// Engine C: 14 Visual & Layout)
// ============================================================================

const std::vector<PlaybackEffectMeta>& builtin_playback_effects() {
    static const std::vector<PlaybackEffectMeta> kCatalog = {
        // ---- Engine A: Real-time WASAPI Audio DSP (0..31) ----
        {
            PlaybackEffectId::VinylWarmth,
            "vinyl-warmth",
            "Album Glow & Warm Sound",
            "Warmth & Tone",
            "Audio + Visual",
            "Adds warm vacuum-tube harmonics, velvety 8.5 kHz air roll-off, rich low end, and ambient album glow.",
            "Warm tube harmonics + album glow active",
            "Warm",
            true, false, true, 0.0f,
        },
        {
            PlaybackEffectId::LateNightWhisper,
            "late-night-whisper",
            "Night Volume Control",
            "Dynamics & Vibe",
            "Audio DSP",
            "Gently lifts quiet lyrics and tames sudden loud peaks with an ISO-226 low-volume contour for late-night listening.",
            "Night compressor + loudness contour active",
            "Night",
            true, false, false, 0.0f,
        },
        {
            PlaybackEffectId::TapeSaturation,
            "tape-saturation",
            "Analog Tape Warmth",
            "Warmth & Tone",
            "Audio DSP",
            "Smooth magnetic tape soft-clipping with a classic 65 Hz head bump and silky high-frequency rounding.",
            "Analog tape drive + 65 Hz head bump",
            "Analog",
            true, false, false, 0.0f,
        },
        {
            PlaybackEffectId::ConcertHall,
            "concert-hall",
            "Concert Hall Reverb",
            "Space & Reverb",
            "Audio DSP",
            "Lush stereo Schroeder/Freeverb acoustic hall that opens dry tracks into a natural symphony space.",
            "Stereo Concert Hall reverb active",
            "Space",
            true, false, false, 0.0f,
        },
        {
            PlaybackEffectId::IntimateClub,
            "intimate-club",
            "Studio Room Ambience",
            "Space & Reverb",
            "Audio DSP",
            "Tight early-reflection studio acoustics that give dry headphones a realistic, natural room feel.",
            "Tight studio room reflections active",
            "Room",
            true, false, false, 0.0f,
        },
        {
            PlaybackEffectId::CathedralWash,
            "cathedral-wash",
            "Cathedral Reverb",
            "Space & Reverb",
            "Audio DSP",
            "Expansive, slow-blooming cathedral tail that turns vocals and synths into an atmospheric soundscape.",
            "Long atmospheric cathedral tail active",
            "Ambient",
            true, false, false, 0.0f,
        },
        {
            PlaybackEffectId::Wide3dStage,
            "wide-3d-stage",
            "3D Wide Soundstage",
            "Space & Reverb",
            "Audio DSP",
            "Mid/Side stereo expander that widens instruments beyond your headphones while keeping bass tightly centered below 120 Hz.",
            "3D Mid/Side stereo stage widened",
            "3D",
            true, false, false, 0.0f,
        },
        {
            PlaybackEffectId::Orbit8dAudio,
            "orbit-8d-audio",
            "8D Rotating Audio",
            "Space & Reverb",
            "Audio DSP",
            "Smoothly orbits the music 360 degrees around your head with binaural depth and subtle room reflections.",
            "360-degree 8D spatial orbit rotating",
            "8D",
            true, false, false, 0.0f,
        },
        {
            PlaybackEffectId::HaasDepth,
            "haas-depth",
            "Stereo Depth Widener",
            "Space & Reverb",
            "Audio DSP",
            "Adds a clean 11 ms psychoacoustic Haas delay on highs for instant width without hollowing out the bass.",
            "11 ms Haas stereo depth active",
            "Wide",
            true, false, false, 0.0f,
        },
        {
            PlaybackEffectId::MonoSingleEar,
            "mono-single-ear",
            "Single-Earbud Mono",
            "Space & Reverb",
            "Audio DSP",
            "Cleanly sums left and right channels into phase-safe mono so you never miss half a song with one earbud in.",
            "Phase-safe mono mixdown active",
            "Mono",
            true, false, false, 0.0f,
        },
        {
            PlaybackEffectId::SubBassSynth,
            "sub-bass-synth",
            "Deep Sub-Bass Boost",
            "Warmth & Tone",
            "Audio DSP",
            "Musical 55 Hz low-shelf lift paired with warm sub-harmonic punch that brings deep weight to any headphone.",
            "55 Hz sub-bass shelf + punch active",
            "Bass",
            true, false, false, 0.0f,
        },
        {
            PlaybackEffectId::BassTightener,
            "bass-tightener",
            "Tight Punchy Bass",
            "Warmth & Tone",
            "Audio DSP",
            "Cleans out muddy subsonic rumble below 35 Hz and focuses punchy kick energy right at 85 Hz.",
            "35 Hz rumble cut + 85 Hz kick focus",
            "Punch",
            true, false, false, 0.0f,
        },
        {
            PlaybackEffectId::VocalSpotlight,
            "vocal-spotlight",
            "Vocal Spotlight",
            "Warmth & Tone",
            "Audio DSP",
            "Lifts center vocal presence by +4.5 dB around 2.4 kHz and gently tucks backing sides so lyrics stand out.",
            "+4.5 dB vocal presence spotlight active",
            "Vocals",
            true, false, false, 0.0f,
        },
        {
            PlaybackEffectId::KaraokeVocalCut,
            "karaoke-vocal-cut",
            "Karaoke Vocal Remover",
            "Warmth & Tone",
            "Audio DSP",
            "Cancels center-panned lead vocals between 220 Hz and 4.2 kHz while preserving bass and stereo instruments.",
            "Center vocal band cancel active",
            "Karaoke",
            true, false, false, 0.0f,
        },
        {
            PlaybackEffectId::EarFatigueShield,
            "ear-fatigue-shield",
            "Ear Fatigue Shield",
            "Warmth & Tone",
            "Audio DSP",
            "Smoothly tames harsh upper-mid sibilance at 3.8 kHz and 6.5 kHz for effortless all-day listening.",
            "3.8 kHz & 6.5 kHz de-harsh shield active",
            "Comfort",
            true, false, false, 0.0f,
        },
        {
            PlaybackEffectId::CrystalAirExciter,
            "crystal-air-exciter",
            "Crystal Air Exciter",
            "Warmth & Tone",
            "Audio DSP",
            "Generates delicate high-frequency harmonic sparkle above 6 kHz to bring dull recordings back to life.",
            "6 kHz+ harmonic air sparkle active",
            "Air",
            true, false, false, 0.0f,
        },
        {
            PlaybackEffectId::AutoLoudnessLevel,
            "auto-loudness-level",
            "Auto Volume Leveler",
            "Dynamics & Vibe",
            "Audio DSP",
            "Smooth real-time automatic gain control that keeps quiet acoustic songs and loud pop tracks at a steady level.",
            "Real-time AGC loudness leveling active",
            "Level",
            true, false, false, 0.0f,
        },
        {
            PlaybackEffectId::PunchTransient,
            "punch-transient",
            "Drum & Beat Punch",
            "Dynamics & Vibe",
            "Audio DSP",
            "Fast-attack transient shaper that makes kicks, snares, and plucks snap with crisp rhythmic impact.",
            "Fast transient beat enhancer active",
            "Beat",
            true, false, false, 0.0f,
        },
        {
            PlaybackEffectId::LofiVintageRadio,
            "lofi-vintage-radio",
            "Lo-Fi Vintage Radio",
            "Dynamics & Vibe",
            "Audio DSP",
            "Nostalgic 380 Hz - 3.6 kHz tabletop radio bandpass with warm tube grit for cozy retro vibes.",
            "380 Hz - 3.6 kHz vintage radio active",
            "Lo-Fi",
            true, false, false, 0.0f,
        },
        {
            PlaybackEffectId::CassetteWowFlutter,
            "cassette-wow-flutter",
            "Retro Cassette Vibe",
            "Dynamics & Vibe",
            "Audio DSP",
            "Subtle dual-LFO tape pitch wow & flutter paired with warm magnetic cassette tone.",
            "Cassette wow/flutter + warm tone active",
            "Retro",
            true, false, false, 0.0f,
        },
        {
            PlaybackEffectId::VinylCrackleBed,
            "vinyl-crackle-bed",
            "Cozy Vinyl Crackle",
            "Mood & Ambience",
            "Audio DSP",
            "Mixes soft, procedural warm vinyl dust and gentle needle crackle cleanly underneath your music.",
            "Warm vinyl crackle texture active",
            "Cozy",
            true, false, false, 0.0f,
        },
        {
            PlaybackEffectId::UnderwaterMuffle,
            "underwater-muffle",
            "Cozy Muffled Focus",
            "Dynamics & Vibe",
            "Audio DSP",
            "Smooth 480 Hz resonant low-pass filter creating that warm 'music playing in the next room' study vibe.",
            "480 Hz cozy muffled study filter active",
            "Study",
            true, false, false, 0.0f,
        },
        {
            PlaybackEffectId::ChorusShimmer,
            "chorus-shimmer",
            "Dreamy Stereo Chorus",
            "Dynamics & Vibe",
            "Audio DSP",
            "Dual-LFO stereo chorus shimmer that wraps guitars, keys, and vocals in lush width.",
            "Dual-LFO dreamy stereo chorus active",
            "Dreamy",
            true, false, false, 0.0f,
        },
        {
            PlaybackEffectId::DubEchoSpace,
            "dub-echo-space",
            "Warm Dub Echo",
            "Dynamics & Vibe",
            "Audio DSP",
            "Rhythmic stereo ping-pong tape delay with warm darkening feedback tails.",
            "Stereo warm dub feedback echo active",
            "Echo",
            true, false, false, 0.0f,
        },
        {
            PlaybackEffectId::BrownNoiseFocus,
            "brown-noise-focus",
            "Soft Brown Noise Bed",
            "Mood & Ambience",
            "Audio DSP",
            "Blends a velvety, low-level warm brown noise bed beneath your music to mask distractions and aid focus.",
            "Soft warm brown noise bed active",
            "Focus",
            true, false, false, 0.0f,
        },
        {
            PlaybackEffectId::RainAmbienceBed,
            "rain-ambience-bed",
            "Gentle Rain Ambience",
            "Mood & Ambience",
            "Audio DSP",
            "Mixes a soft, filtered raindrop ambience bed under your playlist for calm studying or winding down.",
            "Gentle rain ambience bed active",
            "Rain",
            true, false, false, 0.0f,
        },
        {
            PlaybackEffectId::SlowedReverbFx,
            "slowed-reverb-fx",
            "Slowed + Reverb Mode",
            "Mood & Ambience",
            "Audio + Speed",
            "Drops playback to a hypnotic 0.85x pace and wraps every track in a lush, dark concert hall reverb.",
            "0.85x slowed pace + dark hall reverb",
            "0.85x",
            true, true, false, 0.85f,
        },
        {
            PlaybackEffectId::NightcoreEnergyFx,
            "nightcore-energy-fx",
            "Nightcore Energy Mode",
            "Mood & Ambience",
            "Audio + Speed",
            "Boosts playback to an energetic 1.18x tempo with crisp treble sparkle and punchy forward brightness.",
            "1.18x energetic speed + bright sparkle",
            "1.18x",
            true, true, false, 1.18f,
        },
        {
            PlaybackEffectId::VaporwaveDreamFx,
            "vaporwave-dream-fx",
            "Vaporwave Chill Mode",
            "Mood & Ambience",
            "Audio + Speed",
            "Slows playback to 0.82x and layers dreamy stereo chorus shimmer with warm vintage tape saturation.",
            "0.82x chill speed + chorus & tape warmth",
            "0.82x",
            true, true, false, 0.82f,
        },
        {
            PlaybackEffectId::TelephoneWalkieFx,
            "telephone-walkie-fx",
            "Walkie-Talkie / Phone Filter",
            "Dynamics & Vibe",
            "Audio DSP",
            "Tight 500 Hz - 2.6 kHz telephone bandpass with soft overdrive for instant classic comms character.",
            "500 Hz - 2.6 kHz phone filter active",
            "FX",
            true, false, false, 0.0f,
        },
        {
            PlaybackEffectId::BinauralSpeakerSim,
            "binaural-speaker-sim",
            "Headphone Speaker Feel",
            "Space & Reverb",
            "Audio DSP",
            "Natural BS2B acoustic crossfeed so headphones image cleanly in front of you like nearfield studio monitors.",
            "Nearfield speaker crossfeed active",
            "Studio",
            true, false, false, 0.0f,
        },
        {
            PlaybackEffectId::SoftClipMaximizer,
            "soft-clip-maximizer",
            "Loudness Maximizer",
            "Dynamics & Vibe",
            "Audio DSP",
            "Clean soft-clipping output boost with a true-peak ceiling for fuller, punchier volume without harsh distortion.",
            "Soft-clip loudness maximizer active",
            "Boost",
            true, false, false, 0.0f,
        },

        // ---- Engine B: Playback Automation & Timers (32..45) ----
        {
            PlaybackEffectId::SilentStartFix,
            "silent-start-fix",
            "Fix Silent Track Starts",
            "Playback & Timers",
            "Playback Auto",
            "Detects Apple Music silent-playback stalls when starting a new song and automatically recovers audio cleanly.",
            "Silent-start watchdog armed",
            "Fix",
            false, true, false, 0.0f,
        },
        {
            PlaybackEffectId::Automix,
            "automix",
            "DJ Automix Transitions",
            "Playback & Timers",
            "Playback Auto",
            "Seamlessly beat-matches and blends songs together with smooth DJ bass-swap and crossfade transitions.",
            "DJ Automix transitions enabled",
            "DJ",
            false, true, false, 0.0f,
        },
        {
            PlaybackEffectId::FocusFlowTimer,
            "focus-flow-timer",
            "25m Focus Flow Timer",
            "Playback & Timers",
            "Timer",
            "Starts a 25-minute Pomodoro study session that gently fades down and pauses your music when time is up.",
            "25m Pomodoro focus timer running",
            "25m",
            false, true, false, 0.0f,
        },
        {
            PlaybackEffectId::SmartIntroSkip,
            "smart-intro-skip",
            "Smart Intro Skip",
            "Playback & Timers",
            "Playback Auto",
            "Automatically skips long dead-air silence at the beginning of tracks so the music starts right away.",
            "Skipping silent track intros",
            "Skip",
            false, true, false, 0.0f,
        },
        {
            PlaybackEffectId::SleepFade,
            "sleep-fade",
            "20m Sleep Fade Timer",
            "Playback & Timers",
            "Timer",
            "Gradually lowers your volume over 20 minutes and pauses playback cleanly so you can drift off to sleep.",
            "20m sleep fade countdown active",
            "20m",
            false, true, false, 0.0f,
        },
        {
            PlaybackEffectId::StopAfterSong,
            "stop-after-song",
            "Stop After Current Song",
            "Playback & Timers",
            "Playback Auto",
            "Automatically pauses playback right when the currently playing song finishes—no abrupt cutoffs.",
            "Will pause cleanly when this track ends",
            "1-Track",
            false, true, false, 0.0f,
        },
        {
            PlaybackEffectId::SpeedChill90,
            "speed-chill-90",
            "0.90x Chill Pace",
            "Playback & Timers",
            "Playback Speed",
            "Slows playback smoothly to 0.90x for a laid-back, unhurried groove without altering your EQ.",
            "Playback speed set to 0.90x",
            "0.90x",
            false, true, false, 0.90f,
        },
        {
            PlaybackEffectId::SpeedStudy95,
            "speed-study-95",
            "0.95x Relaxed Study",
            "Playback & Timers",
            "Playback Speed",
            "Subtly relaxes song tempo to 0.95x for calm focus while keeping vocals natural.",
            "Playback speed set to 0.95x",
            "0.95x",
            false, true, false, 0.95f,
        },
        {
            PlaybackEffectId::SpeedBrisk110,
            "speed-brisk-110",
            "1.10x Brisk Tempo",
            "Playback & Timers",
            "Playback Speed",
            "Steps playback up to a crisp 1.10x tempo to add upbeat momentum to coding or commuting.",
            "Playback speed set to 1.10x",
            "1.10x",
            false, true, false, 1.10f,
        },
        {
            PlaybackEffectId::SpeedWorkout125,
            "speed-workout-125",
            "1.25x Workout Pace",
            "Playback & Timers",
            "Playback Speed",
            "Drives playback at a high-energy 1.25x pace built for running, cardio, and gym sessions.",
            "Playback speed set to 1.25x",
            "1.25x",
            false, true, false, 1.25f,
        },
        {
            PlaybackEffectId::SkipShortSkits,
            "skip-short-skits",
            "Auto-Skip Short Skits",
            "Playback & Timers",
            "Playback Auto",
            "Automatically skips short album interludes and spoken skits under 45 seconds so full songs keep flowing.",
            "Auto-skipping tracks under 45s",
            "<45s",
            false, true, false, 0.0f,
        },
        {
            PlaybackEffectId::FadeInStarts,
            "fade-in-starts",
            "Soft Track Fade-In",
            "Playback & Timers",
            "Playback Auto",
            "Applies a gentle 1.2-second volume fade-in whenever a new song starts so sudden intros never startle you.",
            "1.2s soft fade-in on track start",
            "Fade",
            false, true, false, 0.0f,
        },
        {
            PlaybackEffectId::SafeVolumeCap,
            "safe-volume-cap",
            "Ear-Safe Volume Cap (-6 dB)",
            "Playback & Timers",
            "Audio Safety",
            "Enforces a smooth -6 dBFS true-peak ceiling on output audio to protect sensitive ears and headphones.",
            "Output peak capped at -6.0 dBFS",
            "-6 dB",
            false, true, false, 0.0f,
        },
        {
            PlaybackEffectId::QuickSleep10m,
            "quick-sleep-10m",
            "10m Quick Nap Timer",
            "Playback & Timers",
            "Timer",
            "Starts a quick 10-minute power-nap countdown that smoothly fades out and pauses playback.",
            "10m quick nap fade timer running",
            "10m",
            false, true, false, 0.0f,
        },

        // ---- Engine C: Visual & Layout Effects (46..59) ----
        {
            PlaybackEffectId::KineticLyrics,
            "kinetic-lyrics",
            "Kinetic Lyrics Glow",
            "Visual & Layout",
            "Visual FX",
            "Highlights active synced lyrics with a lively themed accent glow in the Apple Music Lyrics view.",
            "Themed kinetic lyrics glow active",
            "Lyrics",
            false, false, true, 0.0f,
        },
        {
            PlaybackEffectId::OpticalGlass,
            "optical-glass",
            "Frosted Optical Glass Bar",
            "Visual & Layout",
            "Visual FX",
            "Applies a translucent frosted Acrylic glass finish to the top Apple Music transport bar.",
            "Frosted Acrylic player bar active",
            "Glass",
            false, false, true, 0.0f,
        },
        {
            PlaybackEffectId::PaperGrain,
            "paper-grain",
            "Warm Low-Glare Paper Tint",
            "Visual & Layout",
            "Visual FX",
            "Overlays a gentle, low-glare warm matte paper tint across the canvas to reduce harsh screen fatigue.",
            "Low-glare warm paper canvas active",
            "Matte",
            false, false, true, 0.0f,
        },
        {
            PlaybackEffectId::SignalMonitor,
            "signal-monitor",
            "Live Audio Quality Badge",
            "Visual & Layout",
            "Visual FX",
            "Displays a live sample-rate and bit-depth signal badge right inside the Apple Music transport bar.",
            "Live audio quality badge visible",
            "HUD",
            false, false, true, 0.0f,
        },
        {
            PlaybackEffectId::CompactSidebar,
            "compact-sidebar",
            "Compact Playlist Sidebar",
            "Visual & Layout",
            "Layout",
            "Tightens sidebar row height and padding so significantly more playlists and library sections fit on screen.",
            "Compact dense sidebar layout active",
            "Dense",
            false, false, true, 0.0f,
        },
        {
            PlaybackEffectId::FloatingPillBar,
            "floating-pill-bar",
            "Floating Pill Transport Bar",
            "Visual & Layout",
            "Layout",
            "Elevates the now-playing transport bar into a sleek floating rounded pill container.",
            "Floating rounded pill bar active",
            "Pill",
            false, false, true, 0.0f,
        },
        {
            PlaybackEffectId::BigNowPlayingTitle,
            "big-now-playing-title",
            "Large Now-Playing Title",
            "Visual & Layout",
            "Layout",
            "Enlarges and bolds the current track title in the top LCD bar for effortless glanceability.",
            "Larger bold track title active",
            "Type",
            false, false, true, 0.0f,
        },
        {
            PlaybackEffectId::AccentPlayGlow,
            "accent-play-glow",
            "Accent Now-Playing Glow",
            "Visual & Layout",
            "Visual FX",
            "Frames the top LCD now-playing display with a crisp themed accent border highlight.",
            "Themed accent LCD border active",
            "Glow",
            false, false, true, 0.0f,
        },
        {
            PlaybackEffectId::ZenFocusMode,
            "zen-focus-mode",
            "Zen Focus Mode",
            "Visual & Layout",
            "Layout",
            "Collapses sidebar clutter for a clean, distraction-free full-canvas listening view.",
            "Distraction-free Zen layout active",
            "Zen",
            false, false, true, 0.0f,
        },
        {
            PlaybackEffectId::SharpStudioCorners,
            "sharp-studio-corners",
            "Sharp Architectural Corners",
            "Visual & Layout",
            "Layout",
            "Switches UI panels, search bars, and transport cards to crisp 2px studio-hardware corners.",
            "Crisp 2px hardware corners active",
            "Sharp",
            false, false, true, 0.0f,
        },
        {
            PlaybackEffectId::UltraRoundCorners,
            "ultra-round-corners",
            "Ultra-Round Pill Corners",
            "Visual & Layout",
            "Layout",
            "Softens the LCD display, search bar, and transport controls with smooth 18px pill geometry.",
            "Soft 18px pill corners active",
            "Round",
            false, false, true, 0.0f,
        },
        {
            PlaybackEffectId::HighContrastText,
            "high-contrast-text",
            "High-Contrast Typography",
            "Visual & Layout",
            "Visual FX",
            "Boosts text contrast across headers, track titles, and labels for razor-sharp readability.",
            "High-contrast crisp ink active",
            "Clarity",
            false, false, true, 0.0f,
        },
        {
            PlaybackEffectId::LiveBeatBar,
            "live-beat-bar",
            "Live Audio Beat Bar",
            "Visual & Layout",
            "Visual FX",
            "Adds a smooth, real-time audio-reactive energy meter bar along the top now-playing display.",
            "Audio-reactive top beat bar active",
            "Live",
            false, false, true, 0.0f,
        },
    };
    return kCatalog;
}

std::optional<PlaybackEffectId> find_playback_effect_by_key(std::string_view key) {
    if (key.empty()) {
        return std::nullopt;
    }
    for (const auto& meta : builtin_playback_effects()) {
        if (meta.key == key) {
            return meta.id;
        }
    }
    return std::nullopt;
}

const PlaybackEffectMeta* find_playback_effect_meta(PlaybackEffectId id) noexcept {
    const auto idx = static_cast<std::size_t>(id);
    const auto& catalog = builtin_playback_effects();
    if (idx >= catalog.size()) {
        return nullptr;
    }
    return &catalog[idx];
}

float resolve_playback_rate_override(std::uint64_t mask) noexcept {
    // Check explicit speed presets first, then mood-speed modes.
    constexpr std::array<std::pair<PlaybackEffectId, float>, 7> kSpeedEffects = {{
        {PlaybackEffectId::SpeedChill90, 0.90f},
        {PlaybackEffectId::SpeedStudy95, 0.95f},
        {PlaybackEffectId::SpeedBrisk110, 1.10f},
        {PlaybackEffectId::SpeedWorkout125, 1.25f},
        {PlaybackEffectId::SlowedReverbFx, 0.85f},
        {PlaybackEffectId::NightcoreEnergyFx, 1.18f},
        {PlaybackEffectId::VaporwaveDreamFx, 0.82f},
    }};
    for (const auto& [id, rate] : kSpeedEffects) {
        if (has_playback_effect(mask, id)) {
            return rate;
        }
    }
    return 1.0f;
}

// ============================================================================
// Biquad Design (RBJ Audio EQ Cookbook, double-precision coefficients)
// ============================================================================

void PlaybackEffectsRack::Biquad::set_lowpass(double freq_hz, double fs, double q) noexcept {
    const double f0 = clamp_freq(freq_hz, fs);
    const double safe_q = std::clamp(q, 0.1, 18.0);
    const double w0 = kTwoPi * f0 / std::clamp(fs, 8000.0, 384000.0);
    const double cw0 = std::cos(w0);
    const double sw0 = std::sin(w0);
    const double alpha = sw0 / (2.0 * safe_q);
    const double a0 = 1.0 + alpha;
    b0 = ((1.0 - cw0) * 0.5) / a0;
    b1 = (1.0 - cw0) / a0;
    b2 = b0;
    a1 = (-2.0 * cw0) / a0;
    a2 = (1.0 - alpha) / a0;
}

void PlaybackEffectsRack::Biquad::set_highpass(double freq_hz, double fs, double q) noexcept {
    const double f0 = clamp_freq(freq_hz, fs);
    const double safe_q = std::clamp(q, 0.1, 18.0);
    const double w0 = kTwoPi * f0 / std::clamp(fs, 8000.0, 384000.0);
    const double cw0 = std::cos(w0);
    const double sw0 = std::sin(w0);
    const double alpha = sw0 / (2.0 * safe_q);
    const double a0 = 1.0 + alpha;
    b0 = ((1.0 + cw0) * 0.5) / a0;
    b1 = -(1.0 + cw0) / a0;
    b2 = b0;
    a1 = (-2.0 * cw0) / a0;
    a2 = (1.0 - alpha) / a0;
}

void PlaybackEffectsRack::Biquad::set_bandpass(double freq_hz, double fs, double q) noexcept {
    const double f0 = clamp_freq(freq_hz, fs);
    const double safe_q = std::clamp(q, 0.1, 18.0);
    const double w0 = kTwoPi * f0 / std::clamp(fs, 8000.0, 384000.0);
    const double cw0 = std::cos(w0);
    const double sw0 = std::sin(w0);
    const double alpha = sw0 / (2.0 * safe_q);
    const double a0 = 1.0 + alpha;
    b0 = alpha / a0;
    b1 = 0.0;
    b2 = -alpha / a0;
    a1 = (-2.0 * cw0) / a0;
    a2 = (1.0 - alpha) / a0;
}

void PlaybackEffectsRack::Biquad::set_peaking(double freq_hz, double fs, double q, double gain_db) noexcept {
    const double f0 = clamp_freq(freq_hz, fs);
    const double safe_q = std::clamp(q, 0.1, 18.0);
    const double w0 = kTwoPi * f0 / std::clamp(fs, 8000.0, 384000.0);
    const double cw0 = std::cos(w0);
    const double sw0 = std::sin(w0);
    const double alpha = sw0 / (2.0 * safe_q);
    const double a = std::pow(10.0, std::clamp(gain_db, -24.0, 24.0) / 40.0);
    const double a0 = 1.0 + alpha / a;
    b0 = (1.0 + alpha * a) / a0;
    b1 = (-2.0 * cw0) / a0;
    b2 = (1.0 - alpha * a) / a0;
    a1 = (-2.0 * cw0) / a0;
    a2 = (1.0 - alpha / a) / a0;
}

void PlaybackEffectsRack::Biquad::set_lowshelf(double freq_hz, double fs, double q, double gain_db) noexcept {
    const double f0 = clamp_freq(freq_hz, fs);
    const double safe_q = std::clamp(q, 0.1, 12.0);
    const double w0 = kTwoPi * f0 / std::clamp(fs, 8000.0, 384000.0);
    const double cw0 = std::cos(w0);
    const double sw0 = std::sin(w0);
    const double alpha = sw0 / (2.0 * safe_q);
    const double a = std::pow(10.0, std::clamp(gain_db, -24.0, 24.0) / 40.0);
    const double two_sqrt_a_alpha = 2.0 * std::sqrt(a) * alpha;
    const double a0 = (a + 1.0) + (a - 1.0) * cw0 + two_sqrt_a_alpha;
    b0 = (a * ((a + 1.0) - (a - 1.0) * cw0 + two_sqrt_a_alpha)) / a0;
    b1 = (2.0 * a * ((a - 1.0) - (a + 1.0) * cw0)) / a0;
    b2 = (a * ((a + 1.0) - (a - 1.0) * cw0 - two_sqrt_a_alpha)) / a0;
    a1 = (-2.0 * ((a - 1.0) + (a + 1.0) * cw0)) / a0;
    a2 = ((a + 1.0) + (a - 1.0) * cw0 - two_sqrt_a_alpha) / a0;
}

void PlaybackEffectsRack::Biquad::set_highshelf(double freq_hz, double fs, double q, double gain_db) noexcept {
    const double f0 = clamp_freq(freq_hz, fs);
    const double safe_q = std::clamp(q, 0.1, 12.0);
    const double w0 = kTwoPi * f0 / std::clamp(fs, 8000.0, 384000.0);
    const double cw0 = std::cos(w0);
    const double sw0 = std::sin(w0);
    const double alpha = sw0 / (2.0 * safe_q);
    const double a = std::pow(10.0, std::clamp(gain_db, -24.0, 24.0) / 40.0);
    const double two_sqrt_a_alpha = 2.0 * std::sqrt(a) * alpha;
    const double a0 = (a + 1.0) - (a - 1.0) * cw0 + two_sqrt_a_alpha;
    b0 = (a * ((a + 1.0) + (a - 1.0) * cw0 + two_sqrt_a_alpha)) / a0;
    b1 = (-2.0 * a * ((a - 1.0) + (a + 1.0) * cw0)) / a0;
    b2 = (a * ((a + 1.0) + (a - 1.0) * cw0 - two_sqrt_a_alpha)) / a0;
    a1 = (2.0 * ((a - 1.0) - (a + 1.0) * cw0)) / a0;
    a2 = ((a + 1.0) - (a - 1.0) * cw0 - two_sqrt_a_alpha) / a0;
}

void PlaybackEffectsRack::Biquad::set_allpass(double freq_hz, double fs, double q) noexcept {
    const double f0 = clamp_freq(freq_hz, fs);
    const double safe_q = std::clamp(q, 0.1, 18.0);
    const double w0 = kTwoPi * f0 / std::clamp(fs, 8000.0, 384000.0);
    const double cw0 = std::cos(w0);
    const double sw0 = std::sin(w0);
    const double alpha = sw0 / (2.0 * safe_q);
    const double a0 = 1.0 + alpha;
    b0 = (1.0 - alpha) / a0;
    b1 = (-2.0 * cw0) / a0;
    b2 = (1.0 + alpha) / a0;
    a1 = (-2.0 * cw0) / a0;
    a2 = (1.0 - alpha) / a0;
}

void PlaybackEffectsRack::LR4BandSplit::configure(double f_low_hz, double f_high_hz, double fs) noexcept {
    constexpr double kButterQ = 0.7071067811865476;
    lp1_a.set_lowpass(f_low_hz, fs, kButterQ);
    lp1_b.set_lowpass(f_low_hz, fs, kButterQ);
    hp1_a.set_highpass(f_low_hz, fs, kButterQ);
    hp1_b.set_highpass(f_low_hz, fs, kButterQ);

    lp2_a.set_lowpass(f_high_hz, fs, kButterQ);
    lp2_b.set_lowpass(f_high_hz, fs, kButterQ);
    hp2_a.set_highpass(f_high_hz, fs, kButterQ);
    hp2_b.set_highpass(f_high_hz, fs, kButterQ);

    // 2nd-order Butterworth allpass at f_high_hz matches the exact phase of (LP4 + HP4) at f_high_hz.
    low_phase_ap.set_allpass(f_high_hz, fs, kButterQ);
}

void PlaybackEffectsRack::LR4BandSplit::reset() noexcept {
    lp1_a.reset();
    lp1_b.reset();
    hp1_a.reset();
    hp1_b.reset();
    lp2_a.reset();
    lp2_b.reset();
    hp2_a.reset();
    hp2_b.reset();
    low_phase_ap.reset();
}

void PlaybackEffectsRack::LR4BandSplit::split(float x, float& low, float& mid, float& air) noexcept {
    const float low_raw = lp1_b.tick(lp1_a.tick(x));
    low = low_phase_ap.tick(low_raw);
    const float mid_high = hp1_b.tick(hp1_a.tick(x));
    mid = lp2_b.tick(lp2_a.tick(mid_high));
    air = hp2_b.tick(hp2_a.tick(mid_high));
}

// ============================================================================
// Stereo Schroeder / Freeverb Reverb Tank (Pre-allocated Flat Storage)
// ============================================================================

void PlaybackEffectsRack::ReverbTank::prepare(
    double fs,
    const std::array<double, kNumCombs>& comb_ms,
    const std::array<double, kNumAllpass>& ap_ms,
    double stereo_spread_ms,
    float fb,
    float damping,
    double hp_hz,
    double lp_hz) {
    const double safe_fs = std::clamp(fs, 8000.0, 384000.0);
    feedback = std::clamp(fb, 0.1f, 0.94f);
    damp = std::clamp(damping, 0.05f, 0.85f);
    pre_hp.set_highpass(hp_hz, safe_fs, 0.7071);
    pre_lp.set_lowpass(lp_hz, safe_fs, 0.7071);

    std::size_t total = 0;
    auto alloc_view = [&](DelayView& v, double ms) {
        const std::size_t len = std::max<std::size_t>(16u, static_cast<std::size_t>(std::llround(ms * 0.001 * safe_fs)));
        v.offset = total;
        v.length = len;
        v.idx = 0;
        v.lp_state = 0.0f;
        total += len;
    };

    for (std::size_t i = 0; i < kNumCombs; ++i) {
        alloc_view(comb_l[i], comb_ms[i]);
        alloc_view(comb_r[i], comb_ms[i] + stereo_spread_ms);
    }
    for (std::size_t i = 0; i < kNumAllpass; ++i) {
        alloc_view(ap_l[i], ap_ms[i]);
        alloc_view(ap_r[i], ap_ms[i] + stereo_spread_ms * 0.65);
    }
    storage.assign(total, 0.0f);
    pre_hp.reset();
    pre_lp.reset();
}

void PlaybackEffectsRack::ReverbTank::reset() noexcept {
    std::fill(storage.begin(), storage.end(), 0.0f);
    for (std::size_t i = 0; i < kNumCombs; ++i) {
        comb_l[i].idx = 0;
        comb_l[i].lp_state = 0.0f;
        comb_r[i].idx = 0;
        comb_r[i].lp_state = 0.0f;
    }
    for (std::size_t i = 0; i < kNumAllpass; ++i) {
        ap_l[i].idx = 0;
        ap_r[i].idx = 0;
    }
    pre_hp.reset();
    pre_lp.reset();
}

void PlaybackEffectsRack::ReverbTank::process(float in_l, float in_r, float& out_l, float& out_r) noexcept {
    if (storage.empty()) {
        out_l = 0.0f;
        out_r = 0.0f;
        return;
    }
    const float fl = pre_lp.l.tick(pre_hp.l.tick(in_l));
    const float fr = pre_lp.r.tick(pre_hp.r.tick(in_r));
    // Gentle cross-feed into stereo tank keeps stereo image wide and balanced.
    const float tank_in_l = 0.25f * (0.78f * fl + 0.22f * fr);
    const float tank_in_r = 0.25f * (0.78f * fr + 0.22f * fl);

    float sum_l = 0.0f;
    float sum_r = 0.0f;
    const float damp_inv = 1.0f - damp;

    for (std::size_t i = 0; i < kNumCombs; ++i) {
        auto& cl = comb_l[i];
        float* const bl = storage.data() + cl.offset;
        const float yl = bl[cl.idx];
        cl.lp_state = flush_denormal(yl * damp_inv + cl.lp_state * damp);
        bl[cl.idx] = flush_denormal(tank_in_l + cl.lp_state * feedback);
        if (++cl.idx >= cl.length) {
            cl.idx = 0;
        }
        sum_l += yl;

        auto& cr = comb_r[i];
        float* const br = storage.data() + cr.offset;
        const float yr = br[cr.idx];
        cr.lp_state = flush_denormal(yr * damp_inv + cr.lp_state * damp);
        br[cr.idx] = flush_denormal(tank_in_r + cr.lp_state * feedback);
        if (++cr.idx >= cr.length) {
            cr.idx = 0;
        }
        sum_r += yr;
    }

    for (std::size_t i = 0; i < kNumAllpass; ++i) {
        auto& al = ap_l[i];
        float* const bl = storage.data() + al.offset;
        const float buf_out_l = bl[al.idx];
        const float new_l = -sum_l + buf_out_l;
        bl[al.idx] = flush_denormal(sum_l + buf_out_l * 0.5f);
        if (++al.idx >= al.length) {
            al.idx = 0;
        }
        sum_l = new_l;

        auto& ar = ap_r[i];
        float* const br = storage.data() + ar.offset;
        const float buf_out_r = br[ar.idx];
        const float new_r = -sum_r + buf_out_r;
        br[ar.idx] = flush_denormal(sum_r + buf_out_r * 0.5f);
        if (++ar.idx >= ar.length) {
            ar.idx = 0;
        }
        sum_r = new_r;
    }

    out_l = sum_l;
    out_r = sum_r;
}

// ============================================================================
// Stereo Modulated Fractional Delay Line (Pre-allocated)
// ============================================================================

void PlaybackEffectsRack::ModDelayStereo::prepare(double fs, double max_ms) {
    const double safe_fs = std::clamp(fs, 8000.0, 384000.0);
    cap = std::max<std::size_t>(32u, static_cast<std::size_t>(std::ceil(max_ms * 0.001 * safe_fs)) + 8u);
    buf_l.assign(cap, 0.0f);
    buf_r.assign(cap, 0.0f);
    write_idx = 0;
}

void PlaybackEffectsRack::ModDelayStereo::reset() noexcept {
    std::fill(buf_l.begin(), buf_l.end(), 0.0f);
    std::fill(buf_r.begin(), buf_r.end(), 0.0f);
    write_idx = 0;
}

void PlaybackEffectsRack::ModDelayStereo::write(float l, float r) noexcept {
    if (buf_l.empty()) {
        return;
    }
    buf_l[write_idx] = flush_denormal(l);
    buf_r[write_idx] = flush_denormal(r);
    if (++write_idx >= cap) {
        write_idx = 0;
    }
}

void PlaybackEffectsRack::ModDelayStereo::read_frac(
    float delay_samples_l,
    float delay_samples_r,
    float& out_l,
    float& out_r) const noexcept {
    if (cap < 4u || buf_l.empty()) {
        out_l = 0.0f;
        out_r = 0.0f;
        return;
    }
    const float max_d = static_cast<float>(cap - 2u);
    const auto sample_from = [&](const std::vector<float>& buf, float d) noexcept -> float {
        const float clamped = std::clamp(d, 1.0f, max_d);
        double pos = static_cast<double>(write_idx) - 1.0 - static_cast<double>(clamped);
        while (pos < 0.0) {
            pos += static_cast<double>(cap);
        }
        const std::size_t i0 = static_cast<std::size_t>(pos) % cap;
        const std::size_t i1 = (i0 + 1u) % cap;
        const float frac = static_cast<float>(pos - std::floor(pos));
        return buf[i0] * (1.0f - frac) + buf[i1] * frac;
    };
    out_l = sample_from(buf_l, delay_samples_l);
    out_r = sample_from(buf_r, delay_samples_r);
}

// ============================================================================
// PlaybackEffectsRack Construction, Preparation & Reset
// ============================================================================

PlaybackEffectsRack::PlaybackEffectsRack() noexcept {
    configure_filters(48000.0);
}

void PlaybackEffectsRack::configure_filters(double fs) noexcept {
    const double safe_fs = std::clamp(fs, 8000.0, 384000.0);
    sample_rate_hz_ = safe_fs;

    // ~17 ms click-free linear crossfade step
    wet_step_ = static_cast<float>(1.0 / std::max(64.0, safe_fs * 0.017));

    // 0: VinylWarmth
    vinyl_low_.set_lowshelf(110.0, safe_fs, 0.7071, 2.8);
    vinyl_air_.set_highshelf(8500.0, safe_fs, 0.7071, -2.5);
    vinyl_dc_.set_highpass(18.0, safe_fs, 0.7071);

    // 1: LateNightWhisper
    night_low_.set_lowshelf(95.0, safe_fs, 0.7071, 3.6);
    night_high_.set_highshelf(9000.0, safe_fs, 0.7071, 2.4);
    night_att_ = time_const_coeff(0.008, safe_fs);
    night_rel_ = time_const_coeff(0.120, safe_fs);

    // 2: TapeSaturation
    tape_bump_.set_peaking(65.0, safe_fs, 1.1, 3.2);
    tape_hf_.set_highshelf(10500.0, safe_fs, 0.7071, -2.0);
    tape_dc_.set_highpass(18.0, safe_fs, 0.7071);

    // 4: IntimateClub
    club_lp_.set_lowpass(5600.0, safe_fs, 0.7071);

    // 6: Wide3dStage
    wide_lp_.set_lowpass(120.0, safe_fs, 0.7071);
    wide_hp_.set_highpass(120.0, safe_fs, 0.7071);

    // 7: Orbit8dAudio (~0.16 Hz full circle = 6.25 s)
    orbit_inc_ = kTwoPi * 0.16 / safe_fs;
    orbit_rear_lp_.set_lowpass(3200.0, safe_fs, 0.7071);

    // 8: HaasDepth
    haas_lp_.set_lowpass(180.0, safe_fs, 0.7071);
    haas_hp_.set_highpass(180.0, safe_fs, 0.7071);

    // 10: SubBassSynth
    sub_shelf_.set_lowshelf(55.0, safe_fs, 0.75, 5.5);
    sub_extract_lp_.set_lowpass(95.0, safe_fs, 0.7071);
    sub_guard_hp_.set_highpass(26.0, safe_fs, 0.7071);

    // 11: BassTightener
    tight_hp_.set_highpass(35.0, safe_fs, 0.7071);
    tight_kick_.set_peaking(85.0, safe_fs, 1.35, 3.8);
    tight_mud_.set_peaking(240.0, safe_fs, 1.2, -2.0);

    // 12: VocalSpotlight
    vocal_mid_presence_.set_peaking(2400.0, safe_fs, 1.1, 4.5);
    vocal_mid_clarity_.set_peaking(4200.0, safe_fs, 1.4, 1.8);

    // 13: KaraokeVocalCut
    karaoke_hp_.set_highpass(220.0, safe_fs, 0.7071);
    karaoke_lp_.set_lowpass(4200.0, safe_fs, 0.7071);

    // 14: EarFatigueShield
    fatigue_cut1_.set_peaking(3800.0, safe_fs, 1.6, -3.8);
    fatigue_cut2_.set_peaking(6500.0, safe_fs, 1.8, -3.5);
    fatigue_shelf_.set_highshelf(11000.0, safe_fs, 0.7071, -1.6);

    // 15: CrystalAirExciter
    air_hp_.set_highpass(6000.0, safe_fs, 0.7071);
    air_shelf_.set_highshelf(8500.0, safe_fs, 0.7071, 3.2);

    // 16: AutoLoudnessLevel
    agc_att_ = time_const_coeff(0.035, safe_fs);
    agc_rel_ = time_const_coeff(0.320, safe_fs);
    agc_slew_ = time_const_coeff(0.045, safe_fs);

    // 17: PunchTransient
    trans_fast_att_ = time_const_coeff(0.0008, safe_fs);
    trans_fast_rel_ = time_const_coeff(0.025, safe_fs);
    trans_slow_att_ = time_const_coeff(0.022, safe_fs);
    trans_slow_rel_ = time_const_coeff(0.160, safe_fs);
    punch_low_.set_peaking(100.0, safe_fs, 1.2, 2.0);
    punch_snap_.set_peaking(3200.0, safe_fs, 1.3, 1.8);

    // 18: LofiVintageRadio
    lofi_hp_.set_highpass(380.0, safe_fs, 0.7071);
    lofi_lp_.set_lowpass(3600.0, safe_fs, 0.7071);
    lofi_nose_.set_peaking(1400.0, safe_fs, 1.4, 2.8);

    // 19: CassetteWowFlutter
    wow_inc_ = kTwoPi * 0.55 / safe_fs;
    flutter_inc_ = kTwoPi * 6.3 / safe_fs;
    cassette_lp_.set_lowpass(9500.0, safe_fs, 0.7071);
    cassette_warm_.set_lowshelf(100.0, safe_fs, 0.7071, 2.2);

    // 20: VinylCrackleBed
    crackle_bp_.set_bandpass(2400.0, safe_fs, 1.4);
    crackle_hiss_lp_.set_lowpass(4800.0, safe_fs, 0.7071);

    // 21: UnderwaterMuffle
    muffle_lp1_.set_lowpass(480.0, safe_fs, 1.35);
    muffle_lp2_.set_lowpass(480.0, safe_fs, 0.90);

    // 22: ChorusShimmer
    chorus_inc1_ = kTwoPi * 0.42 / safe_fs;
    chorus_inc2_ = kTwoPi * 0.67 / safe_fs;

    // 23: DubEchoSpace
    dub_fb_lp_.set_lowpass(2800.0, safe_fs, 0.7071);
    dub_fb_hp_.set_highpass(180.0, safe_fs, 0.7071);

    // 24: BrownNoiseFocus
    brown_hp_.set_highpass(35.0, safe_fs, 0.7071);
    brown_lp_.set_lowpass(550.0, safe_fs, 0.7071);

    // 25: RainAmbienceBed
    rain_sheet_hp_.set_highpass(650.0, safe_fs, 0.7071);
    rain_sheet_lp_.set_lowpass(5600.0, safe_fs, 0.7071);
    rain_drop_bp_.set_bandpass(2600.0, safe_fs, 2.2);
    rain_swell_inc_ = kTwoPi * 0.11 / safe_fs;

    // 26: SlowedReverbFx
    slowed_warm_.set_lowshelf(115.0, safe_fs, 0.7071, 2.4);

    // 27: NightcoreEnergyFx
    nightcore_air_.set_highshelf(6500.0, safe_fs, 0.7071, 4.0);
    nightcore_presence_.set_peaking(3200.0, safe_fs, 1.3, 2.4);
    nightcore_punch_.set_peaking(105.0, safe_fs, 1.2, 2.0);
    nightcore_hp_.set_highpass(40.0, safe_fs, 0.7071);

    // 28: VaporwaveDreamFx
    vapor_inc_ = kTwoPi * 0.28 / safe_fs;
    vapor_lp_.set_lowpass(7200.0, safe_fs, 0.7071);
    vapor_warm_.set_lowshelf(140.0, safe_fs, 0.7071, 2.6);

    // 29: TelephoneWalkieFx
    phone_hp1_.set_highpass(500.0, safe_fs, 0.7071);
    phone_hp2_.set_highpass(500.0, safe_fs, 0.7071);
    phone_lp1_.set_lowpass(2600.0, safe_fs, 0.7071);
    phone_lp2_.set_lowpass(2600.0, safe_fs, 0.7071);
    phone_nose_.set_peaking(1600.0, safe_fs, 1.5, 3.2);

    // 30: BinauralSpeakerSim (BS2B-inspired nearfield crossfeed)
    bs2b_cross_lp_.set_lowpass(700.0, safe_fs, 0.7071);
    bs2b_direct_hs_.set_highshelf(700.0, safe_fs, 0.7071, 2.0);

    // 44: SafeVolumeCap
    safe_cap_att_ = time_const_coeff(0.0004, safe_fs);
    safe_cap_rel_ = time_const_coeff(0.065, safe_fs);

    // Studio BetterAM Sing (3-band phase-coherent LR4: <180 Hz bass, 180-7500 Hz vocal, >7500 Hz air)
    sing_split_l_.configure(180.0, 7500.0, safe_fs);
    sing_split_r_.configure(180.0, 7500.0, safe_fs);
    sing_split_c_.configure(180.0, 7500.0, safe_fs);
    sing_pow_coeff_ = time_const_coeff(0.008, safe_fs);
    sing_coh_att_ = time_const_coeff(0.008, safe_fs);
    sing_coh_rel_ = time_const_coeff(0.045, safe_fs);
    sing_param_slew_ = time_const_coeff(0.015, safe_fs);
    sing_amb_lp_.set_lowpass(3200.0, safe_fs, 0.7071);

    // ITU-R BS.1770-4 K-weighted Atmos Loudness Leveler (16ch pre-filter + RLB high-pass)
    for (std::size_t c = 0; c < kMaxAtmosChannels; ++c) {
        atmos_k_shelf_[c].set_highshelf(1681.974450955533, safe_fs, 0.7071752369554196, 3.999843853973347);
        atmos_k_hp_[c].set_highpass(38.13547087602444, safe_fs, 0.5003270373238773);
    }
    atmos_rms_coeff_ = time_const_coeff(0.400, safe_fs);
    atmos_att_ = time_const_coeff(0.120, safe_fs);
    atmos_rel_ = time_const_coeff(0.350, safe_fs);
}

void PlaybackEffectsRack::prepare(double sample_rate_hz, std::uint32_t channels) {
    const double safe_fs = std::clamp(sample_rate_hz, 8000.0, 384000.0);
    channels_ = std::max<std::uint32_t>(1u, channels);
    configure_filters(safe_fs);

    // Reverb tanks (pre-allocated flat storage)
    hall_reverb_.prepare(
        safe_fs,
        {29.7, 34.1, 38.9, 43.3},
        {5.1, 1.7},
        0.52,
        0.83f,
        0.36f,
        140.0,
        7200.0);
    cathedral_reverb_.prepare(
        safe_fs,
        {41.3, 47.9, 55.7, 63.1},
        {7.3, 2.9},
        0.68,
        0.91f,
        0.26f,
        120.0,
        6400.0);
    slowed_reverb_.prepare(
        safe_fs,
        {35.3, 41.9, 48.7, 56.3},
        {6.1, 2.3},
        0.58,
        0.87f,
        0.50f,
        130.0,
        4600.0);

    // IntimateClub early reflection lines (~45 ms)
    club_cap_ = std::max<std::size_t>(64u, static_cast<std::size_t>(std::ceil(safe_fs * 0.048)) + 8u);
    club_buf_l_.assign(club_cap_, 0.0f);
    club_buf_r_.assign(club_cap_, 0.0f);
    club_write_ = 0;
    constexpr std::array<double, 6> kClubMsL = {7.1, 13.7, 19.3, 25.9, 31.7, 38.3};
    constexpr std::array<double, 6> kClubMsR = {8.9, 15.1, 21.7, 27.3, 34.1, 40.9};
    for (std::size_t i = 0; i < 6u; ++i) {
        club_taps_l_[i] = std::clamp(
            static_cast<std::size_t>(std::llround(kClubMsL[i] * 0.001 * safe_fs)),
            std::size_t{1u},
            club_cap_ - 2u);
        club_taps_r_[i] = std::clamp(
            static_cast<std::size_t>(std::llround(kClubMsR[i] * 0.001 * safe_fs)),
            std::size_t{1u},
            club_cap_ - 2u);
    }

    // Orbit8dAudio subtle room depth line (~26 ms)
    orbit_room_cap_ = std::max<std::size_t>(64u, static_cast<std::size_t>(std::ceil(safe_fs * 0.028)) + 8u);
    orbit_room_l_.assign(orbit_room_cap_, 0.0f);
    orbit_room_r_.assign(orbit_room_cap_, 0.0f);
    orbit_room_write_ = 0;

    // HaasDepth (11.0 ms)
    haas_delay_samples_ = std::max<std::size_t>(4u, static_cast<std::size_t>(std::llround(safe_fs * 0.011)));
    haas_cap_ = haas_delay_samples_ + 16u;
    haas_buf_r_.assign(haas_cap_, 0.0f);
    haas_write_ = 0;

    // Modulated delay lines (Cassette, Chorus, Vaporwave)
    cassette_delay_.prepare(safe_fs, 25.0);
    chorus_delay_.prepare(safe_fs, 40.0);
    vapor_delay_.prepare(safe_fs, 45.0);

    // DubEchoSpace (L = 375 ms, R = 500 ms)
    dub_delay_l_ = std::max<std::size_t>(16u, static_cast<std::size_t>(std::llround(safe_fs * 0.375)));
    dub_delay_r_ = std::max<std::size_t>(16u, static_cast<std::size_t>(std::llround(safe_fs * 0.500)));
    dub_cap_ = std::max(dub_delay_l_, dub_delay_r_) + 32u;
    dub_buf_l_.assign(dub_cap_, 0.0f);
    dub_buf_r_.assign(dub_cap_, 0.0f);
    dub_write_ = 0;

    // BinauralSpeakerSim ITD (~0.25 ms)
    bs2b_delay_samples_ = std::max<std::size_t>(2u, static_cast<std::size_t>(std::llround(safe_fs * 0.00025)));
    bs2b_cap_ = bs2b_delay_samples_ + 8u;
    bs2b_itd_l_.assign(bs2b_cap_, 0.0f);
    bs2b_itd_r_.assign(bs2b_cap_, 0.0f);
    bs2b_write_ = 0;

    // BetterAM Sing subtle stereo ambience micro-delay lines (7.0 ms L, 11.0 ms R)
    sing_amb_delay_l_ = std::max<std::size_t>(4u, static_cast<std::size_t>(std::llround(safe_fs * 0.007)));
    sing_amb_delay_r_ = std::max<std::size_t>(6u, static_cast<std::size_t>(std::llround(safe_fs * 0.011)));
    sing_amb_cap_ = std::max(sing_amb_delay_l_, sing_amb_delay_r_) + 16u;
    sing_amb_buf_l_.assign(sing_amb_cap_, 0.0f);
    sing_amb_buf_r_.assign(sing_amb_cap_, 0.0f);
    sing_amb_write_ = 0;

    reset();
    prepared_ = true;
}

void PlaybackEffectsRack::reset() noexcept {
    wet_.fill(0.0f);
    any_wet_nonzero_ = false;

    vinyl_low_.reset();
    vinyl_air_.reset();
    vinyl_dc_.reset();

    night_low_.reset();
    night_high_.reset();
    night_env_ = 0.0f;
    night_gain_ = 1.0f;

    tape_bump_.reset();
    tape_hf_.reset();
    tape_dc_.reset();

    hall_reverb_.reset();
    cathedral_reverb_.reset();
    slowed_reverb_.reset();
    slowed_warm_.reset();

    std::fill(club_buf_l_.begin(), club_buf_l_.end(), 0.0f);
    std::fill(club_buf_r_.begin(), club_buf_r_.end(), 0.0f);
    club_write_ = 0;
    club_lp_.reset();

    wide_lp_.reset();
    wide_hp_.reset();

    orbit_phase_ = 0.0;
    orbit_rear_lp_.reset();
    std::fill(orbit_room_l_.begin(), orbit_room_l_.end(), 0.0f);
    std::fill(orbit_room_r_.begin(), orbit_room_r_.end(), 0.0f);
    orbit_room_write_ = 0;

    haas_lp_.reset();
    haas_hp_.reset();
    std::fill(haas_buf_r_.begin(), haas_buf_r_.end(), 0.0f);
    haas_write_ = 0;

    sub_shelf_.reset();
    sub_extract_lp_.reset();
    sub_guard_hp_.reset();

    tight_hp_.reset();
    tight_kick_.reset();
    tight_mud_.reset();

    vocal_mid_presence_.reset();
    vocal_mid_clarity_.reset();

    karaoke_hp_.reset();
    karaoke_lp_.reset();

    fatigue_cut1_.reset();
    fatigue_cut2_.reset();
    fatigue_shelf_.reset();

    air_hp_.reset();
    air_shelf_.reset();

    agc_rms_sq_ = 0.025f;
    agc_gain_ = 1.0f;

    trans_fast_ = 0.0f;
    trans_slow_ = 0.0f;
    punch_low_.reset();
    punch_snap_.reset();

    lofi_hp_.reset();
    lofi_lp_.reset();
    lofi_nose_.reset();

    cassette_delay_.reset();
    wow_phase_ = 0.0;
    flutter_phase_ = 0.0;
    cassette_lp_.reset();
    cassette_warm_.reset();

    crackle_rng_.state = 0xA531C9E7u;
    crackle_bp_.reset();
    crackle_hiss_lp_.reset();
    crackle_pop_env_l_ = 0.0f;
    crackle_pop_env_r_ = 0.0f;

    muffle_lp1_.reset();
    muffle_lp2_.reset();

    chorus_delay_.reset();
    chorus_phase1_ = 0.0;
    chorus_phase2_ = 0.0;
    chorus_fb_l_ = 0.0f;
    chorus_fb_r_ = 0.0f;

    std::fill(dub_buf_l_.begin(), dub_buf_l_.end(), 0.0f);
    std::fill(dub_buf_r_.begin(), dub_buf_r_.end(), 0.0f);
    dub_write_ = 0;
    dub_fb_lp_.reset();
    dub_fb_hp_.reset();

    brown_rng_.state = 0x5B7D21A3u;
    brown_state_l_ = 0.0f;
    brown_state_r_ = 0.0f;
    brown_hp_.reset();
    brown_lp_.reset();

    rain_rng_.state = 0x91E43C6Bu;
    rain_sheet_hp_.reset();
    rain_sheet_lp_.reset();
    rain_drop_bp_.reset();
    rain_swell_phase_ = 0.0;

    nightcore_air_.reset();
    nightcore_presence_.reset();
    nightcore_punch_.reset();
    nightcore_hp_.reset();

    vapor_delay_.reset();
    vapor_phase_ = 0.0;
    vapor_lp_.reset();
    vapor_warm_.reset();

    phone_hp1_.reset();
    phone_hp2_.reset();
    phone_lp1_.reset();
    phone_lp2_.reset();
    phone_nose_.reset();

    bs2b_cross_lp_.reset();
    bs2b_direct_hs_.reset();
    std::fill(bs2b_itd_l_.begin(), bs2b_itd_l_.end(), 0.0f);
    std::fill(bs2b_itd_r_.begin(), bs2b_itd_r_.end(), 0.0f);
    bs2b_write_ = 0;

    safe_cap_gain_ = 1.0f;

    sing_split_l_.reset();
    sing_split_r_.reset();
    sing_split_c_.reset();
    sing_pow_l_ = 0.0f;
    sing_pow_r_ = 0.0f;
    sing_cross_lr_ = 0.0f;
    sing_coh_ = 0.0f;
    sing_balance_ = 1.0f;
    sing_vocal_level_smooth_ = std::clamp(cfg_sing_vocal_level_.load(std::memory_order_acquire), 0.0f, 1.0f);
    std::fill(sing_amb_buf_l_.begin(), sing_amb_buf_l_.end(), 0.0f);
    std::fill(sing_amb_buf_r_.begin(), sing_amb_buf_r_.end(), 0.0f);
    sing_amb_write_ = 0;
    sing_amb_lp_.reset();

    for (std::size_t c = 0; c < kMaxAtmosChannels; ++c) {
        atmos_k_shelf_[c].reset();
        atmos_k_hp_[c].reset();
    }
    atmos_k_power_ = 0.0f;
    atmos_gain_ = 1.0f;
}

void PlaybackEffectsRack::set_enabled_mask(std::uint64_t mask) noexcept {
    enabled_mask_.store(mask, std::memory_order_release);
}

void PlaybackEffectsRack::set_config(const PlaybackEffectsConfig& cfg) noexcept {
    cfg_sing_karaoke_enabled_.store(cfg.sing_karaoke_enabled, std::memory_order_release);
    cfg_sing_vocal_level_.store(std::clamp(cfg.sing_vocal_level, 0.0f, 1.0f), std::memory_order_release);
    cfg_sing_vocal_isolate_.store(cfg.sing_vocal_isolate, std::memory_order_release);
    cfg_atmos_leveler_enabled_.store(cfg.atmos_leveler_enabled, std::memory_order_release);
}

PlaybackEffectsConfig PlaybackEffectsRack::config() const noexcept {
    PlaybackEffectsConfig cfg{};
    cfg.sing_karaoke_enabled = cfg_sing_karaoke_enabled_.load(std::memory_order_acquire);
    cfg.sing_vocal_level = cfg_sing_vocal_level_.load(std::memory_order_acquire);
    cfg.sing_vocal_isolate = cfg_sing_vocal_isolate_.load(std::memory_order_acquire);
    cfg.atmos_leveler_enabled = cfg_atmos_leveler_enabled_.load(std::memory_order_acquire);
    return cfg;
}

float PlaybackEffectsRack::sanitize(float x) noexcept {
    return std::isfinite(x) ? x : 0.0f;
}

float PlaybackEffectsRack::soft_clip_master(float x) noexcept {
    if (!std::isfinite(x)) {
        return 0.0f;
    }
    constexpr float kThreshold = 0.90f;
    constexpr float kHeadroom = 0.085f; // Asymptotic ceiling = 0.985f (< 1.0f)
    const float ax = std::abs(x);
    if (ax <= kThreshold) {
        return x;
    }
    const float out = kThreshold + kHeadroom * std::tanh((ax - kThreshold) / kHeadroom);
    return std::copysign(out, x);
}

// ============================================================================
// Real-Time Processing Entry Point (ZERO allocations, ZERO locks, click-free)
// ============================================================================

void PlaybackEffectsRack::process_interleaved_f32(
    float* pcm,
    std::uint32_t channels,
    std::size_t frames) noexcept {
    if (!pcm || channels == 0u || frames == 0u) {
        return;
    }

    const std::uint64_t active_mask = enabled_mask_.load(std::memory_order_acquire) & kAudioDspEffectsMask;
    const bool sing_karaoke_on = cfg_sing_karaoke_enabled_.load(std::memory_order_acquire);
    const bool sing_isolate_on = cfg_sing_vocal_isolate_.load(std::memory_order_acquire);
    const float sing_vocal_level_target = std::clamp(
        cfg_sing_vocal_level_.load(std::memory_order_acquire),
        0.0f,
        1.0f);
    const bool sing_active = sing_karaoke_on || sing_isolate_on;
    const bool atmos_leveler_on = cfg_atmos_leveler_enabled_.load(std::memory_order_acquire);

    if (active_mask == 0ULL && !sing_active && !atmos_leveler_on && !any_wet_nonzero_) {
        // Fast 100% bit-exact zero-write early return!
        return;
    }

    // Build target wet mask for the 35 slots (0..31 Engine A, 32 SafeVolumeCap, 33 Sing, 34 AtmosLeveler)
    std::array<float, kWetSlotCount> targets{};
    for (std::size_t i = 0; i < kAudioDspEffectCount; ++i) {
        targets[i] = ((active_mask & (1ULL << i)) != 0ULL) ? 1.0f : 0.0f;
    }
    targets[kSafeCapSlot] = has_playback_effect(active_mask, PlaybackEffectId::SafeVolumeCap) ? 1.0f : 0.0f;
    targets[kSingSlot] = sing_active ? 1.0f : 0.0f;
    targets[kAtmosLevelerSlot] = atmos_leveler_on ? 1.0f : 0.0f;

    const float fs_f = static_cast<float>(sample_rate_hz_);
    const float step = wet_step_;

    for (std::size_t f = 0; f < frames; ++f) {
        // Advance per-effect wet envelopes smoothly (click-free ON/OFF transitions)
        const float prev_sing_w = wet_[kSingSlot];
        bool sample_has_active_wet = false;
        for (std::size_t i = 0; i < kWetSlotCount; ++i) {
            const float prev_w = wet_[i];
            const float tgt = targets[i];
            float w = prev_w;
            if (w < tgt) {
                w = std::min(tgt, w + step);
            } else if (w > tgt) {
                w = std::max(tgt, w - step);
            }
            wet_[i] = w;
            if (w > 0.0f) {
                sample_has_active_wet = true;
            } else if (prev_w > 0.0f) {
                // Effect just finished fading cleanly to 0: clear delay tails so future re-enable is pristine.
                switch (i) {
                    case 3: hall_reverb_.reset(); break;
                    case 4:
                        std::fill(club_buf_l_.begin(), club_buf_l_.end(), 0.0f);
                        std::fill(club_buf_r_.begin(), club_buf_r_.end(), 0.0f);
                        club_lp_.reset();
                        break;
                    case 5: cathedral_reverb_.reset(); break;
                    case 7:
                        std::fill(orbit_room_l_.begin(), orbit_room_l_.end(), 0.0f);
                        std::fill(orbit_room_r_.begin(), orbit_room_r_.end(), 0.0f);
                        orbit_rear_lp_.reset();
                        break;
                    case 8:
                        std::fill(haas_buf_r_.begin(), haas_buf_r_.end(), 0.0f);
                        break;
                    case 19: cassette_delay_.reset(); break;
                    case 22:
                        chorus_delay_.reset();
                        chorus_fb_l_ = 0.0f;
                        chorus_fb_r_ = 0.0f;
                        break;
                    case 23:
                        std::fill(dub_buf_l_.begin(), dub_buf_l_.end(), 0.0f);
                        std::fill(dub_buf_r_.begin(), dub_buf_r_.end(), 0.0f);
                        dub_fb_lp_.reset();
                        dub_fb_hp_.reset();
                        break;
                    case 26: slowed_reverb_.reset(); break;
                    case 28: vapor_delay_.reset(); break;
                    case kSingSlot:
                        sing_split_l_.reset();
                        sing_split_r_.reset();
                        sing_split_c_.reset();
                        sing_pow_l_ = 0.0f;
                        sing_pow_r_ = 0.0f;
                        sing_cross_lr_ = 0.0f;
                        sing_coh_ = 0.0f;
                        sing_balance_ = 1.0f;
                        std::fill(sing_amb_buf_l_.begin(), sing_amb_buf_l_.end(), 0.0f);
                        std::fill(sing_amb_buf_r_.begin(), sing_amb_buf_r_.end(), 0.0f);
                        sing_amb_lp_.reset();
                        break;
                    case kAtmosLevelerSlot:
                        for (std::size_t c = 0; c < kMaxAtmosChannels; ++c) {
                            atmos_k_shelf_[c].reset();
                            atmos_k_hp_[c].reset();
                        }
                        atmos_k_power_ = 0.0f;
                        atmos_gain_ = 1.0f;
                        break;
                    default: break;
                }
            }
        }

        if (!sample_has_active_wet) {
            continue;
        }

        if (prev_sing_w == 0.0f && wet_[kSingSlot] > 0.0f) {
            sing_vocal_level_smooth_ = sing_vocal_level_target;
        }

        const std::size_t base = f * channels;
        float l = sanitize(pcm[base]);
        float r = (channels >= 2u) ? sanitize(pcm[base + 1u]) : l;

        // ====================================================================
        // Stage 1: Tonal Shaping, Bass, Vocals & Dynamics
        // ====================================================================

        // 10: SubBassSynth (55 Hz low-shelf + controlled sub punch)
        if (const float w = wet_[10]; w > 0.0f) {
            const float gl = sub_guard_hp_.l.tick(l);
            const float gr = sub_guard_hp_.r.tick(r);
            const float sh_l = sub_shelf_.l.tick(gl);
            const float sh_r = sub_shelf_.r.tick(gr);
            const float sub_l = sub_extract_lp_.l.tick(gl);
            const float sub_r = sub_extract_lp_.r.tick(gr);
            const float punch_l = std::tanh(sub_l * 2.2f) * 0.24f;
            const float punch_r = std::tanh(sub_r * 2.2f) * 0.24f;
            l = lerp_f(l, sh_l + punch_l, w);
            r = lerp_f(r, sh_r + punch_r, w);
        }

        // 11: BassTightener (35 Hz rumble cut + 85 Hz kick focus + 240 Hz mud trim)
        if (const float w = wet_[11]; w > 0.0f) {
            const float tl = tight_mud_.l.tick(tight_kick_.l.tick(tight_hp_.l.tick(l)));
            const float tr = tight_mud_.r.tick(tight_kick_.r.tick(tight_hp_.r.tick(r)));
            l = lerp_f(l, tl, w);
            r = lerp_f(r, tr, w);
        }

        // 12: VocalSpotlight (+4.5 dB @ 2.4 kHz Mid presence + gentle side reduction)
        if (const float w = wet_[12]; w > 0.0f) {
            const float mid = 0.5f * (l + r);
            const float side = 0.5f * (l - r);
            const float vm = vocal_mid_clarity_.tick(vocal_mid_presence_.tick(mid));
            const float vs = side * 0.72f;
            l = lerp_f(l, vm + vs, w);
            r = lerp_f(r, vm - vs, w);
        }

        // 13: KaraokeVocalCut (Mid-channel 220 Hz - 4.2 kHz band-cancel)
        if (const float w = wet_[13]; w > 0.0f) {
            const float mid = 0.5f * (l + r);
            const float side = 0.5f * (l - r);
            const float vocal_band = karaoke_lp_.tick(karaoke_hp_.tick(mid));
            const float km = mid - 0.88f * vocal_band;
            const float ks = side * 1.12f;
            l = lerp_f(l, km + ks, w);
            r = lerp_f(r, km - ks, w);
        }

        // Studio BetterAM Sing: Phase-Coherent 3-Band LR4 Karaoke / Vocal Isolate
        float sing_center_mid_gain = 1.0f;
        float sing_center_air_gain = 1.0f;
        const float w_sing = wet_[kSingSlot];
        if (w_sing > 0.0f) {
            sing_vocal_level_smooth_ = flush_denormal(
                sing_vocal_level_smooth_ + sing_param_slew_ * (sing_vocal_level_target - sing_vocal_level_smooth_));

            float lo_l = 0.0f, mid_l = 0.0f, air_l = 0.0f;
            float lo_r = 0.0f, mid_r = 0.0f, air_r = 0.0f;
            sing_split_l_.split(l, lo_l, mid_l, air_l);
            sing_split_r_.split(r, lo_r, mid_r, air_r);

            const float m = 0.5f * (mid_l + mid_r);
            const float s = 0.5f * (mid_l - mid_r);

            // Adaptive center-coherence and L/R energy balance estimators (8 ms attack / 45 ms release)
            sing_pow_l_ = flush_denormal(sing_pow_l_ + sing_pow_coeff_ * (mid_l * mid_l - sing_pow_l_));
            sing_pow_r_ = flush_denormal(sing_pow_r_ + sing_pow_coeff_ * (mid_r * mid_r - sing_pow_r_));
            sing_cross_lr_ = flush_denormal(sing_cross_lr_ + sing_pow_coeff_ * (mid_l * mid_r - sing_cross_lr_));

            const float geom_pow = std::sqrt(std::max(0.0f, sing_pow_l_ * sing_pow_r_));
            const float inst_coh = std::clamp(sing_cross_lr_ / (geom_pow + 1e-9f), 0.0f, 1.0f);
            const float coh_coeff = (inst_coh > sing_coh_) ? sing_coh_att_ : sing_coh_rel_;
            sing_coh_ = flush_denormal(sing_coh_ + coh_coeff * (inst_coh - sing_coh_));

            const float inst_bal = std::clamp((2.0f * geom_pow) / (sing_pow_l_ + sing_pow_r_ + 1e-9f), 0.0f, 1.0f);
            sing_balance_ = flush_denormal(sing_balance_ + sing_coh_att_ * (inst_bal - sing_balance_));

            const float air_m = 0.5f * (air_l + air_r);
            const float air_s = 0.5f * (air_l - air_r);

            float sing_l = l;
            float sing_r = r;

            if (sing_isolate_on) {
                // Acapella / Vocal Isolate mode: extract coherent center vocal band, suppress side & sub-bass
                const float bal_curve = std::sqrt(sing_balance_);
                const float iso_mid_gain = bal_curve * (0.88f + 0.12f * sing_coh_);
                constexpr float kIsoSideGain = 0.05f;
                const float out_mid_l = m * iso_mid_gain + s * kIsoSideGain;
                const float out_mid_r = m * iso_mid_gain - s * kIsoSideGain;
                const float out_air_l = air_m * (0.65f * bal_curve) + air_s * 0.06f;
                const float out_air_r = air_m * (0.65f * bal_curve) - air_s * 0.06f;

                sing_l = 0.12f * lo_l + out_mid_l + out_air_l;
                sing_r = 0.12f * lo_r + out_mid_r + out_air_r;
                sing_center_mid_gain = 1.0f;
                sing_center_air_gain = 0.65f;
            } else {
                // Studio Karaoke mode: keep <180 Hz bass 100% intact, attenuate coherent center vocal,
                // preserve wide stereo side instruments + subtle harmonic stereo ambience + de-essed air.
                const float v_lvl = sing_vocal_level_smooth_;
                const float cut_depth = 1.0f - v_lvl;
                const float mid_gain = v_lvl * (1.0f - 0.50f * cut_depth * sing_coh_);
                const float side_gain = 1.0f + 0.10f * cut_depth;
                const float air_mid_gain = 1.0f - 0.35f * cut_depth * (0.4f + 0.6f * sing_coh_);

                float amb_l = 0.0f;
                float amb_r = 0.0f;
                if (!sing_amb_buf_l_.empty() && sing_amb_cap_ > 1u) {
                    const std::size_t rl = (sing_amb_write_ + sing_amb_cap_ - sing_amb_delay_l_) % sing_amb_cap_;
                    const std::size_t rr = (sing_amb_write_ + sing_amb_cap_ - sing_amb_delay_r_) % sing_amb_cap_;
                    const float amb_scale = 0.035f * cut_depth;
                    amb_l = sing_amb_lp_.l.tick(sing_amb_buf_r_[rr]) * amb_scale;
                    amb_r = -sing_amb_lp_.r.tick(sing_amb_buf_l_[rl]) * amb_scale;
                    sing_amb_buf_l_[sing_amb_write_] = flush_denormal(s);
                    sing_amb_buf_r_[sing_amb_write_] = flush_denormal(-s);
                    if (++sing_amb_write_ >= sing_amb_cap_) {
                        sing_amb_write_ = 0;
                    }
                }

                const float out_mid_l = m * mid_gain + s * side_gain + amb_l;
                const float out_mid_r = m * mid_gain - s * side_gain + amb_r;
                const float out_air_l = air_m * air_mid_gain + air_s;
                const float out_air_r = air_m * air_mid_gain - air_s;

                sing_l = lo_l + out_mid_l + out_air_l;
                sing_r = lo_r + out_mid_r + out_air_r;
                sing_center_mid_gain = mid_gain;
                sing_center_air_gain = air_mid_gain;
            }

            l = lerp_f(l, sing_l, w_sing);
            r = lerp_f(r, sing_r, w_sing);
        }

        // 14: EarFatigueShield (3.8 kHz & 6.5 kHz smooth de-harsh cuts)
        if (const float w = wet_[14]; w > 0.0f) {
            const float el = fatigue_shelf_.l.tick(fatigue_cut2_.l.tick(fatigue_cut1_.l.tick(l)));
            const float er = fatigue_shelf_.r.tick(fatigue_cut2_.r.tick(fatigue_cut1_.r.tick(r)));
            l = lerp_f(l, el, w);
            r = lerp_f(r, er, w);
        }

        // 15: CrystalAirExciter (6 kHz+ harmonic air sparkle)
        if (const float w = wet_[15]; w > 0.0f) {
            const float hi_l = air_hp_.l.tick(l);
            const float hi_r = air_hp_.r.tick(r);
            const float exc_l = std::tanh(hi_l * 2.5f) - 0.35f * hi_l;
            const float exc_r = std::tanh(hi_r * 2.5f) - 0.35f * hi_r;
            const float out_l = air_shelf_.l.tick(l) + 0.42f * exc_l;
            const float out_r = air_shelf_.r.tick(r) + 0.42f * exc_r;
            l = lerp_f(l, out_l, w);
            r = lerp_f(r, out_r, w);
        }

        // 1: LateNightWhisper (upward/downward compressor + ISO-226 contour)
        if (const float w = wet_[1]; w > 0.0f) {
            const float lvl = std::max(std::abs(l), std::abs(r));
            const float coeff = (lvl > night_env_) ? night_att_ : night_rel_;
            night_env_ = flush_denormal(night_env_ + coeff * (lvl - night_env_));

            float target_g = 1.0f;
            if (night_env_ > 0.125f) {
                // Downward compression above -18 dBFS (~3.5:1)
                const float ratio_gain = 0.125f * std::pow(night_env_ / 0.125f, 1.0f / 3.5f);
                target_g = ratio_gain / std::max(1e-5f, night_env_);
            } else if (night_env_ > 0.002f && night_env_ < 0.075f) {
                // Upward boost for quiet passages (up to +7 dB = 2.24x)
                target_g = std::min(2.24f, std::pow(0.075f / night_env_, 0.45f));
            }
            night_gain_ = flush_denormal(night_gain_ + night_att_ * (target_g - night_gain_));
            const float cl = night_high_.l.tick(night_low_.l.tick(l * night_gain_));
            const float cr = night_high_.r.tick(night_low_.r.tick(r * night_gain_));
            l = lerp_f(l, cl, w);
            r = lerp_f(r, cr, w);
        }

        // 16: AutoLoudnessLevel (real-time smooth AGC targeting -16 dBFS RMS)
        if (const float w = wet_[16]; w > 0.0f) {
            const float energy = 0.5f * (l * l + r * r);
            const float coeff = (energy > agc_rms_sq_) ? agc_att_ : agc_rel_;
            agc_rms_sq_ = flush_denormal(agc_rms_sq_ + coeff * (energy - agc_rms_sq_));
            const float rms = std::sqrt(std::max(0.0f, agc_rms_sq_));
            float target_g = 1.0f;
            if (rms > 0.0025f) { // Above -52 dBFS noise gate
                constexpr float kTargetRms = 0.16f; // ~-16 dBFS
                target_g = std::clamp(kTargetRms / rms, 0.35f, 3.0f);
            }
            agc_gain_ = flush_denormal(agc_gain_ + agc_slew_ * (target_g - agc_gain_));
            l = lerp_f(l, l * agc_gain_, w);
            r = lerp_f(r, r * agc_gain_, w);
        }

        // 17: PunchTransient (fast-attack transient enhancer for kicks/snares)
        if (const float w = wet_[17]; w > 0.0f) {
            const float peak = std::max(std::abs(l), std::abs(r));
            const float cf = (peak > trans_fast_) ? trans_fast_att_ : trans_fast_rel_;
            const float cs = (peak > trans_slow_) ? trans_slow_att_ : trans_slow_rel_;
            trans_fast_ = flush_denormal(trans_fast_ + cf * (peak - trans_fast_));
            trans_slow_ = flush_denormal(trans_slow_ + cs * (peak - trans_slow_));
            const float attack_delta = std::max(0.0f, trans_fast_ - trans_slow_);
            const float boost = 1.0f + std::min(0.85f, attack_delta * 6.5f);
            const float pl = punch_snap_.l.tick(punch_low_.l.tick(l)) * boost;
            const float pr = punch_snap_.r.tick(punch_low_.r.tick(r)) * boost;
            l = lerp_f(l, pl, w);
            r = lerp_f(r, pr, w);
        }

        // ====================================================================
        // Stage 2: Harmonic Warmth, Saturation & Character Filters
        // ====================================================================

        // 0: VinylWarmth (tube 2nd-harmonic saturation + 8.5 kHz air rolloff + warmth)
        if (const float w = wet_[0]; w > 0.0f) {
            const float wl = vinyl_low_.l.tick(l);
            const float wr = vinyl_low_.r.tick(r);
            const float sat_l = std::tanh(1.45f * (wl + 0.16f * wl * wl)) * 0.86f;
            const float sat_r = std::tanh(1.45f * (wr + 0.16f * wr * wr)) * 0.86f;
            const float out_l = vinyl_air_.l.tick(vinyl_dc_.l.tick(sat_l));
            const float out_r = vinyl_air_.r.tick(vinyl_dc_.r.tick(sat_r));
            l = lerp_f(l, out_l, w);
            r = lerp_f(r, out_r, w);
        }

        // 2: TapeSaturation (magnetic soft-clip + 65 Hz head bump + HF rounding)
        if (const float w = wet_[2]; w > 0.0f) {
            const float bl = tape_bump_.l.tick(l);
            const float br = tape_bump_.r.tick(r);
            const float sat_l = (2.0f / static_cast<float>(kPi)) * std::atan(1.95f * bl) * 0.92f;
            const float sat_r = (2.0f / static_cast<float>(kPi)) * std::atan(1.95f * br) * 0.92f;
            const float out_l = tape_hf_.l.tick(tape_dc_.l.tick(sat_l));
            const float out_r = tape_hf_.r.tick(tape_dc_.r.tick(sat_r));
            l = lerp_f(l, out_l, w);
            r = lerp_f(r, out_r, w);
        }

        // 27: NightcoreEnergyFx (crisp brightness + forward energy + light stereo lift)
        if (const float w = wet_[27]; w > 0.0f) {
            const float nl = nightcore_air_.l.tick(
                nightcore_presence_.l.tick(nightcore_punch_.l.tick(nightcore_hp_.l.tick(l))));
            const float nr = nightcore_air_.r.tick(
                nightcore_presence_.r.tick(nightcore_punch_.r.tick(nightcore_hp_.r.tick(r))));
            const float nm = 0.5f * (nl + nr);
            const float ns = 0.5f * (nl - nr) * 1.18f;
            l = lerp_f(l, nm + ns, w);
            r = lerp_f(r, nm - ns, w);
        }

        // 18: LofiVintageRadio (380 Hz - 3.6 kHz bandpass + gentle grit)
        if (const float w = wet_[18]; w > 0.0f) {
            const float fl = lofi_nose_.l.tick(lofi_lp_.l.tick(lofi_hp_.l.tick(l)));
            const float fr = lofi_nose_.r.tick(lofi_lp_.r.tick(lofi_hp_.r.tick(r)));
            const float gl = std::tanh(2.1f * (fl + 0.08f * fl * fl)) * 0.84f;
            const float gr = std::tanh(2.1f * (fr + 0.08f * fr * fr)) * 0.84f;
            l = lerp_f(l, gl, w);
            r = lerp_f(r, gr, w);
        }

        // 29: TelephoneWalkieFx (tight 500 Hz - 2.6 kHz filter + soft drive)
        if (const float w = wet_[29]; w > 0.0f) {
            const float fl = phone_nose_.l.tick(
                phone_lp2_.l.tick(phone_lp1_.l.tick(phone_hp2_.l.tick(phone_hp1_.l.tick(l)))));
            const float fr = phone_nose_.r.tick(
                phone_lp2_.r.tick(phone_lp1_.r.tick(phone_hp2_.r.tick(phone_hp1_.r.tick(r)))));
            const float dl = std::tanh(2.8f * fl) * 0.80f;
            const float dr = std::tanh(2.8f * fr) * 0.80f;
            l = lerp_f(l, dl, w);
            r = lerp_f(r, dr, w);
        }

        // 21: UnderwaterMuffle (480 Hz resonant low-pass "next room" study vibe)
        if (const float w = wet_[21]; w > 0.0f) {
            const float ml = muffle_lp2_.l.tick(muffle_lp1_.l.tick(l)) * 1.12f;
            const float mr = muffle_lp2_.r.tick(muffle_lp1_.r.tick(r)) * 1.12f;
            l = lerp_f(l, ml, w);
            r = lerp_f(r, mr, w);
        }

        // ====================================================================
        // Stage 3: Pitch Modulation & Stereo Spatialization
        // ====================================================================

        // 19: CassetteWowFlutter (dual-LFO wow/flutter + warm tape tone)
        if (const float w = wet_[19]; w > 0.0f && !cassette_delay_.buf_l.empty()) {
            cassette_delay_.write(l, r);
            wow_phase_ += wow_inc_;
            if (wow_phase_ >= kTwoPi) wow_phase_ -= kTwoPi;
            flutter_phase_ += flutter_inc_;
            if (flutter_phase_ >= kTwoPi) flutter_phase_ -= kTwoPi;

            const float wow = static_cast<float>(std::sin(wow_phase_));
            const float flut = static_cast<float>(std::sin(flutter_phase_));
            const float dl_ms = 5.5f + 2.2f * wow + 0.38f * flut;
            const float dr_ms = 5.7f + 2.2f * wow - 0.35f * flut;
            float cl = 0.0f;
            float cr = 0.0f;
            cassette_delay_.read_frac(dl_ms * 0.001f * fs_f, dr_ms * 0.001f * fs_f, cl, cr);

            const float gain_mod = 1.0f + 0.045f * flut;
            cl = std::tanh(cassette_lp_.l.tick(cassette_warm_.l.tick(cl * gain_mod)) * 1.25f) * 0.92f;
            cr = std::tanh(cassette_lp_.r.tick(cassette_warm_.r.tick(cr * gain_mod)) * 1.25f) * 0.92f;
            l = lerp_f(l, cl, w);
            r = lerp_f(r, cr, w);
        }

        // 22: ChorusShimmer (dual-LFO dreamy stereo chorus)
        if (const float w = wet_[22]; w > 0.0f && !chorus_delay_.buf_l.empty()) {
            chorus_delay_.write(l + chorus_fb_l_ * 0.18f, r + chorus_fb_r_ * 0.18f);
            chorus_phase1_ += chorus_inc1_;
            if (chorus_phase1_ >= kTwoPi) chorus_phase1_ -= kTwoPi;
            chorus_phase2_ += chorus_inc2_;
            if (chorus_phase2_ >= kTwoPi) chorus_phase2_ -= kTwoPi;

            const float d1_l = (13.5f + 4.2f * static_cast<float>(std::sin(chorus_phase1_))) * 0.001f * fs_f;
            const float d1_r = (14.5f + 4.2f * static_cast<float>(std::cos(chorus_phase1_))) * 0.001f * fs_f;
            const float d2_l = (18.0f + 3.2f * static_cast<float>(std::cos(chorus_phase2_))) * 0.001f * fs_f;
            const float d2_r = (17.0f + 3.2f * static_cast<float>(std::sin(chorus_phase2_))) * 0.001f * fs_f;

            float c1_l = 0.0f, c1_r = 0.0f, c2_l = 0.0f, c2_r = 0.0f;
            chorus_delay_.read_frac(d1_l, d1_r, c1_l, c1_r);
            chorus_delay_.read_frac(d2_l, d2_r, c2_l, c2_r);
            const float wet_l = 0.5f * (c1_l + c2_l);
            const float wet_r = 0.5f * (c1_r + c2_r);
            chorus_fb_l_ = flush_denormal(wet_l);
            chorus_fb_r_ = flush_denormal(wet_r);
            l = lerp_f(l, 0.72f * l + 0.52f * wet_l, w);
            r = lerp_f(r, 0.72f * r + 0.52f * wet_r, w);
        }

        // 28: VaporwaveDreamFx (slow dreamy chorus shimmer + warm tape saturation)
        if (const float w = wet_[28]; w > 0.0f && !vapor_delay_.buf_l.empty()) {
            vapor_delay_.write(l, r);
            vapor_phase_ += vapor_inc_;
            if (vapor_phase_ >= kTwoPi) vapor_phase_ -= kTwoPi;

            const float dl = (16.5f + 5.2f * static_cast<float>(std::sin(vapor_phase_))) * 0.001f * fs_f;
            const float dr = (17.5f + 5.2f * static_cast<float>(std::cos(vapor_phase_))) * 0.001f * fs_f;
            float vl = 0.0f, vr = 0.0f;
            vapor_delay_.read_frac(dl, dr, vl, vr);

            const float mix_l = 0.65f * l + 0.52f * vl;
            const float mix_r = 0.65f * r + 0.52f * vr;
            const float out_l = std::tanh(vapor_lp_.l.tick(vapor_warm_.l.tick(mix_l)) * 1.35f) * 0.88f;
            const float out_r = std::tanh(vapor_lp_.r.tick(vapor_warm_.r.tick(mix_r)) * 1.35f) * 0.88f;
            l = lerp_f(l, out_l, w);
            r = lerp_f(r, out_r, w);
        }

        // 6: Wide3dStage (Mid/Side expander with mono bass below 120 Hz)
        if (const float w = wet_[6]; w > 0.0f) {
            const float lo_l = wide_lp_.l.tick(l);
            const float lo_r = wide_lp_.r.tick(r);
            const float hi_l = wide_hp_.l.tick(l);
            const float hi_r = wide_hp_.r.tick(r);

            const float mono_lo = 0.5f * (lo_l + lo_r);
            const float mid_hi = 0.5f * (hi_l + hi_r) * 0.92f;
            const float side_hi = 0.5f * (hi_l - hi_r) * 1.72f;
            l = lerp_f(l, mono_lo + mid_hi + side_hi, w);
            r = lerp_f(r, mono_lo + mid_hi - side_hi, w);
        }

        // 8: HaasDepth (11 ms Haas delay on highs without phase collapse on bass)
        if (const float w = wet_[8]; w > 0.0f && !haas_buf_r_.empty()) {
            const float lo_r = haas_lp_.r.tick(r);
            const float hi_r = haas_hp_.r.tick(r);
            const std::size_t read_idx = (haas_write_ + haas_cap_ - haas_delay_samples_) % haas_cap_;
            const float delayed_hi_r = haas_buf_r_[read_idx];
            haas_buf_r_[haas_write_] = flush_denormal(hi_r);
            if (++haas_write_ >= haas_cap_) {
                haas_write_ = 0;
            }
            const float out_r = lo_r + 0.42f * hi_r + 0.62f * delayed_hi_r;
            r = lerp_f(r, out_r, w);
        }

        // 30: BinauralSpeakerSim (BS2B nearfield studio speaker crossfeed)
        if (const float w = wet_[30]; w > 0.0f && !bs2b_itd_l_.empty()) {
            const float x_l = bs2b_cross_lp_.l.tick(l);
            const float x_r = bs2b_cross_lp_.r.tick(r);
            const std::size_t read_idx = (bs2b_write_ + bs2b_cap_ - bs2b_delay_samples_) % bs2b_cap_;
            const float itd_l = bs2b_itd_l_[read_idx];
            const float itd_r = bs2b_itd_r_[read_idx];
            bs2b_itd_l_[bs2b_write_] = flush_denormal(x_l);
            bs2b_itd_r_[bs2b_write_] = flush_denormal(x_r);
            if (++bs2b_write_ >= bs2b_cap_) {
                bs2b_write_ = 0;
            }
            const float dir_l = bs2b_direct_hs_.l.tick(l) * 0.78f;
            const float dir_r = bs2b_direct_hs_.r.tick(r) * 0.78f;
            l = lerp_f(l, dir_l + 0.36f * itd_r, w);
            r = lerp_f(r, dir_r + 0.36f * itd_l, w);
        }

        // 7: Orbit8dAudio (360-degree rotating L/R orbit + rear head-shadow + room depth)
        if (const float w = wet_[7]; w > 0.0f && !orbit_room_l_.empty()) {
            orbit_phase_ += orbit_inc_;
            if (orbit_phase_ >= kTwoPi) {
                orbit_phase_ -= kTwoPi;
            }
            const float sin_p = static_cast<float>(std::sin(orbit_phase_)); // -1 (L) .. +1 (R)
            const float cos_p = static_cast<float>(std::cos(orbit_phase_)); // +1 (front) .. -1 (back)
            const float pan = 0.5f * (sin_p + 1.0f);                        // [0..1]
            const float gain_l = std::cos(pan * static_cast<float>(kPi * 0.5));
            const float gain_r = std::sin(pan * static_cast<float>(kPi * 0.5));

            // Head-shadow darkening when orbiting behind listener
            const float rear_blend = 0.5f * (1.0f - cos_p) * 0.55f;
            const float src_l = lerp_f(l, orbit_rear_lp_.l.tick(l), rear_blend);
            const float src_r = lerp_f(r, orbit_rear_lp_.r.tick(r), rear_blend);
            const float mono_core = 0.5f * (src_l + src_r);

            const std::size_t r1 = (orbit_room_write_ + orbit_room_cap_ - (orbit_room_cap_ / 2u)) % orbit_room_cap_;
            const std::size_t r2 = (orbit_room_write_ + orbit_room_cap_ - (orbit_room_cap_ * 3u / 4u)) % orbit_room_cap_;
            const float room_l = 0.16f * orbit_room_r_[r1];
            const float room_r = 0.16f * orbit_room_l_[r2];
            orbit_room_l_[orbit_room_write_] = flush_denormal(mono_core * gain_l);
            orbit_room_r_[orbit_room_write_] = flush_denormal(mono_core * gain_r);
            if (++orbit_room_write_ >= orbit_room_cap_) {
                orbit_room_write_ = 0;
            }

            const float out_l = (0.30f * src_l + 0.95f * mono_core * gain_l) + room_l;
            const float out_r = (0.30f * src_r + 0.95f * mono_core * gain_r) + room_r;
            l = lerp_f(l, out_l, w);
            r = lerp_f(r, out_r, w);
        }

        // 9: MonoSingleEar (clean phase-safe mono mixdown)
        if (const float w = wet_[9]; w > 0.0f) {
            const float mono = 0.5f * (l + r);
            l = lerp_f(l, mono, w);
            r = lerp_f(r, mono, w);
        }

        // ====================================================================
        // Stage 4: Time-Based Spaces & Echoes (Club, Hall, Cathedral, Slowed, Dub)
        // ====================================================================

        // 23: DubEchoSpace (rhythmic stereo ping-pong feedback delay)
        if (const float w = wet_[23]; w > 0.0f && !dub_buf_l_.empty()) {
            const std::size_t rl = (dub_write_ + dub_cap_ - dub_delay_l_) % dub_cap_;
            const std::size_t rr = (dub_write_ + dub_cap_ - dub_delay_r_) % dub_cap_;
            const float tap_l = dub_buf_l_[rl];
            const float tap_r = dub_buf_r_[rr];

            const float fb_l = std::tanh(dub_fb_lp_.l.tick(dub_fb_hp_.l.tick(tap_r)) * 1.25f) * 0.44f;
            const float fb_r = std::tanh(dub_fb_lp_.r.tick(dub_fb_hp_.r.tick(tap_l)) * 1.25f) * 0.44f;
            dub_buf_l_[dub_write_] = flush_denormal(l + fb_l);
            dub_buf_r_[dub_write_] = flush_denormal(r + fb_r);
            if (++dub_write_ >= dub_cap_) {
                dub_write_ = 0;
            }

            l = lerp_f(l, l + 0.42f * tap_l, w);
            r = lerp_f(r, r + 0.42f * tap_r, w);
        }

        // 4: IntimateClub (tight early-reflection studio room ambience)
        if (const float w = wet_[4]; w > 0.0f && !club_buf_l_.empty()) {
            club_buf_l_[club_write_] = flush_denormal(l);
            club_buf_r_[club_write_] = flush_denormal(r);

            constexpr std::array<float, 6> kTapGains = {0.34f, -0.27f, 0.22f, -0.18f, 0.14f, -0.11f};
            float er_l = 0.0f;
            float er_r = 0.0f;
            for (std::size_t t = 0; t < 6u; ++t) {
                const std::size_t il = (club_write_ + club_cap_ - club_taps_l_[t]) % club_cap_;
                const std::size_t ir = (club_write_ + club_cap_ - club_taps_r_[t]) % club_cap_;
                er_l += kTapGains[t] * ((t & 1u) == 0u ? club_buf_l_[il] : club_buf_r_[il]);
                er_r += kTapGains[t] * ((t & 1u) == 0u ? club_buf_r_[ir] : club_buf_l_[ir]);
            }
            if (++club_write_ >= club_cap_) {
                club_write_ = 0;
            }
            const float damp_l = club_lp_.l.tick(er_l);
            const float damp_r = club_lp_.r.tick(er_r);
            l = lerp_f(l, 0.88f * l + 0.42f * damp_l, w);
            r = lerp_f(r, 0.88f * r + 0.42f * damp_r, w);
        }

        // 3: ConcertHall (Schroeder/Freeverb lush stereo hall)
        if (const float w = wet_[3]; w > 0.0f) {
            float rev_l = 0.0f;
            float rev_r = 0.0f;
            hall_reverb_.process(l, r, rev_l, rev_r);
            l = lerp_f(l, 0.84f * l + 0.36f * rev_l, w);
            r = lerp_f(r, 0.84f * r + 0.36f * rev_r, w);
        }

        // 5: CathedralWash (long atmospheric ambient cathedral tail)
        if (const float w = wet_[5]; w > 0.0f) {
            float rev_l = 0.0f;
            float rev_r = 0.0f;
            cathedral_reverb_.process(l, r, rev_l, rev_r);
            l = lerp_f(l, 0.74f * l + 0.50f * rev_l, w);
            r = lerp_f(r, 0.74f * r + 0.50f * rev_r, w);
        }

        // 26: SlowedReverbFx (lush dark hall reverb + warm low-shelf)
        if (const float w = wet_[26]; w > 0.0f) {
            const float wl = slowed_warm_.l.tick(l);
            const float wr = slowed_warm_.r.tick(r);
            float rev_l = 0.0f;
            float rev_r = 0.0f;
            slowed_reverb_.process(wl, wr, rev_l, rev_r);
            l = lerp_f(l, 0.78f * wl + 0.48f * rev_l, w);
            r = lerp_f(r, 0.78f * wr + 0.48f * rev_r, w);
        }

        // ====================================================================
        // Stage 5: Cozy Procedural Ambient Beds (Vinyl Crackle, Brown Noise, Rain)
        // ====================================================================

        // 20: VinylCrackleBed (procedural warm vinyl dust + gentle needle crackle)
        if (const float w = wet_[20]; w > 0.0f) {
            const float u_l = crackle_rng_.next_unipolar();
            const float u_r = crackle_rng_.next_unipolar();
            float imp_l = 0.0f;
            float imp_r = 0.0f;
            if (u_l > 0.9992f) {
                imp_l = (u_l - 0.9992f) * 280.0f * (crackle_rng_.next_bipolar() >= 0.0f ? 1.0f : -1.0f);
            }
            if (u_r > 0.9992f) {
                imp_r = (u_r - 0.9992f) * 280.0f * (crackle_rng_.next_bipolar() >= 0.0f ? 1.0f : -1.0f);
            }
            crackle_pop_env_l_ = flush_denormal(crackle_pop_env_l_ * 0.86f + imp_l);
            crackle_pop_env_r_ = flush_denormal(crackle_pop_env_r_ * 0.86f + imp_r);
            const float hiss_l = crackle_hiss_lp_.l.tick(crackle_rng_.next_bipolar()) * 0.0085f;
            const float hiss_r = crackle_hiss_lp_.r.tick(crackle_rng_.next_bipolar()) * 0.0085f;
            const float pop_l = crackle_bp_.l.tick(crackle_pop_env_l_) * 0.075f;
            const float pop_r = crackle_bp_.r.tick(crackle_pop_env_r_) * 0.075f;
            l += w * (hiss_l + pop_l);
            r += w * (hiss_r + pop_r);
        }

        // 24: BrownNoiseFocus (velvety low-level warm brown noise bed)
        if (const float w = wet_[24]; w > 0.0f) {
            brown_state_l_ = flush_denormal(std::clamp(brown_state_l_ * 0.985f + brown_rng_.next_bipolar() * 0.045f, -1.0f, 1.0f));
            brown_state_r_ = flush_denormal(std::clamp(brown_state_r_ * 0.985f + brown_rng_.next_bipolar() * 0.045f, -1.0f, 1.0f));
            const float bl = brown_lp_.l.tick(brown_hp_.l.tick(brown_state_l_)) * 0.065f;
            const float br = brown_lp_.r.tick(brown_hp_.r.tick(brown_state_r_)) * 0.065f;
            l += w * bl;
            r += w * br;
        }

        // 25: RainAmbienceBed (soft filtered rain sheet + gentle micro-droplets)
        if (const float w = wet_[25]; w > 0.0f) {
            rain_swell_phase_ += rain_swell_inc_;
            if (rain_swell_phase_ >= kTwoPi) {
                rain_swell_phase_ -= kTwoPi;
            }
            const float swell = 0.85f + 0.15f * static_cast<float>(std::sin(rain_swell_phase_));
            const float sheet_l = rain_sheet_lp_.l.tick(rain_sheet_hp_.l.tick(rain_rng_.next_bipolar())) * 0.032f * swell;
            const float sheet_r = rain_sheet_lp_.r.tick(rain_sheet_hp_.r.tick(rain_rng_.next_bipolar())) * 0.032f * swell;

            const float d_u = rain_rng_.next_unipolar();
            const float drop_l = (d_u > 0.9985f) ? (rain_rng_.next_bipolar() * 0.45f) : 0.0f;
            const float drop_r = (d_u < 0.0015f) ? (rain_rng_.next_bipolar() * 0.45f) : 0.0f;
            const float rain_l = sheet_l + rain_drop_bp_.l.tick(drop_l) * 0.065f;
            const float rain_r = sheet_r + rain_drop_bp_.r.tick(drop_r) * 0.065f;
            l += w * rain_l;
            r += w * rain_r;
        }

        // ====================================================================
        // Stage 6: Output Maximizer, Ear-Safe -6 dBFS Cap & Master Safety Soft-Clip
        // ====================================================================

        // 31: SoftClipMaximizer (clean +4.5 dB soft-clipping output boost with true-peak ceiling)
        if (const float w = wet_[31]; w > 0.0f) {
            constexpr float kDrive = 1.68f; // ~+4.5 dB
            constexpr float kCeil = 0.966f; // -0.3 dBFS
            const float ml = kCeil * std::tanh((l * kDrive) / kCeil);
            const float mr = kCeil * std::tanh((r * kDrive) / kCeil);
            l = lerp_f(l, ml, w);
            r = lerp_f(r, mr, w);
        }

        // ITU-R BS.1770 K-weighted Atmos Loudness Leveler (-14 LUFS target, -48 dBFS gate, -0.5 dBFS limiter)
        const float w_atmos = wet_[kAtmosLevelerSlot];
        float atmos_applied_gain = 1.0f;
        if (w_atmos > 0.0f) {
            const std::uint32_t k_ch = std::min<std::uint32_t>(channels, static_cast<std::uint32_t>(kMaxAtmosChannels));
            float frame_k_pow = 0.0f;
            for (std::uint32_t c = 0u; c < k_ch; ++c) {
                float ch_in = 0.0f;
                if (c == 0u) {
                    ch_in = l;
                } else if (c == 1u) {
                    ch_in = r;
                } else {
                    ch_in = sanitize(pcm[base + c]);
                }
                const float k_val = atmos_k_hp_[c].tick(atmos_k_shelf_[c].tick(ch_in));
                // BS.1770 channel weights: L/R/C = 1.0, LFE (ch 3 on >=4ch) = 0.0, surrounds >= 4 = +1.5 dB (1.4125)
                float ch_weight = 1.0f;
                if (c == 3u && channels >= 4u) {
                    ch_weight = 0.0f;
                } else if (c >= 4u) {
                    ch_weight = 1.41253754f;
                }
                frame_k_pow += ch_weight * k_val * k_val;
            }

            atmos_k_power_ = flush_denormal(atmos_k_power_ + atmos_rms_coeff_ * (frame_k_pow - atmos_k_power_));

            // Gate below -48 dBFS (-48.0 LUFS => K-power <= 10^((-48.0 + 0.691) / 10) ~= 1.858e-5)
            constexpr float kGatePower = 1.858e-5f;
            float target_gain = 1.0f;
            if (atmos_k_power_ > kGatePower) {
                const float lufs = -0.691f + 10.0f * std::log10(atmos_k_power_);
                constexpr float kTargetLufs = -14.0f;
                const float gain_db = std::clamp(kTargetLufs - lufs, -3.0f, 9.0f);
                target_gain = std::pow(10.0f, gain_db * 0.05f);
            }

            const float g_coeff = (target_gain < atmos_gain_) ? atmos_att_ : atmos_rel_;
            atmos_gain_ = flush_denormal(atmos_gain_ + g_coeff * (target_gain - atmos_gain_));
            atmos_applied_gain = atmos_gain_;

            l = lerp_f(l, atmos_peak_limit(l * atmos_applied_gain), w_atmos);
            r = lerp_f(r, atmos_peak_limit(r * atmos_applied_gain), w_atmos);
        }

        // 44: SafeVolumeCap (ear-safe -6.0 dBFS peak limiter)
        float surround_cap_gain = 1.0f;
        const float w_cap = wet_[kSafeCapSlot];
        if (w_cap > 0.0f) {
            float peak = std::max(std::abs(l), std::abs(r));
            for (std::uint32_t c = 2u; c < channels; ++c) {
                float sc = sanitize(pcm[base + c]);
                if (w_atmos > 0.0f) {
                    sc = lerp_f(sc, atmos_peak_limit(sc * atmos_applied_gain), w_atmos);
                }
                peak = std::max(peak, std::abs(sc));
            }
            const float target_g = (peak > 0.450f) ? (0.475f / peak) : 1.0f;
            const float coeff = (target_g < safe_cap_gain_) ? safe_cap_att_ : safe_cap_rel_;
            safe_cap_gain_ = flush_denormal(safe_cap_gain_ + coeff * (target_g - safe_cap_gain_));
            surround_cap_gain = lerp_f(1.0f, safe_cap_gain_, w_cap);
            l = lerp_f(l, safe_cap_clip(l * safe_cap_gain_), w_cap);
            r = lerp_f(r, safe_cap_clip(r * safe_cap_gain_), w_cap);
        }

        // Master NaN-safe transparent soft-clipper (strictly bounded within [-0.985f, +0.985f])
        l = soft_clip_master(l);
        r = soft_clip_master(r);

        if (channels == 1u) {
            pcm[base] = 0.5f * (l + r);
        } else {
            pcm[base] = l;
            pcm[base + 1u] = r;
            for (std::uint32_t c = 2u; c < channels; ++c) {
                float sc = sanitize(pcm[base + c]);
                if (w_sing > 0.0f) {
                    if (c == 2u) {
                        // Multichannel Center channel (FC): 3-band LR4 vocal attenuation / isolation
                        float c_lo = 0.0f, c_mid = 0.0f, c_air = 0.0f;
                        sing_split_c_.split(sc, c_lo, c_mid, c_air);
                        const float c_lo_gain = sing_isolate_on ? 0.12f : 1.0f;
                        const float c_out = c_lo * c_lo_gain + c_mid * sing_center_mid_gain + c_air * sing_center_air_gain;
                        sc = lerp_f(sc, c_out, w_sing);
                    } else if (c == 3u) {
                        // LFE channel (ch 3): left 100% untouched by BetterAM Sing!
                    } else if (sing_isolate_on) {
                        // Surrounds & height beds attenuated in Vocal Isolate mode
                        sc = lerp_f(sc, sc * 0.06f, w_sing);
                    }
                }
                if (w_atmos > 0.0f) {
                    sc = lerp_f(sc, atmos_peak_limit(sc * atmos_applied_gain), w_atmos);
                }
                if (w_cap > 0.0f) {
                    sc = lerp_f(sc, safe_cap_clip(sc * surround_cap_gain), w_cap);
                }
                pcm[base + c] = soft_clip_master(sc);
            }
        }
    }

    // Update any_wet_nonzero_ once at end of block so future bypass blocks exit immediately!
    bool still_active = false;
    for (float w : wet_) {
        if (w > 0.0f) {
            still_active = true;
            break;
        }
    }
    any_wet_nonzero_ = still_active;
}

} // namespace betteram::core
