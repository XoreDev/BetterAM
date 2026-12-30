# Changelog

All notable changes to **Better Apple Music (BetterAM)** are documented in this file.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Fixed
- **Zero-cut silent-start prevention (Apple Music `1.1795.15106.0`):** Conditioned `AVCFQueuePlayer` with a clean `0 -> 1` rate edge before new lead tracks prepare so Apple Music's Windows audio gate opens from frame 0, paired with an in-process dual-point CoreMedia AudioTap vs. WASAPI oracle (`SilentStartOracle`) and a zero-seek 25 ms rate pulse fallback that eliminates premature wakeups and mid-intro `Seek(0)` cuts.
- **Sudden loud volume blasts on track changes:** Hooked `AVCFPlayerSetVolume` (`9/9` IAT hooks) to track and re-enforce the user's in-app volume slider across fresh WASAPI streams, sample-rate switches (`44.1 kHz` <-> `48 kHz`), track advances, and AutoMix handoffs so Apple Music no longer resets to 100% volume unexpectedly.
- **Low-volume track starts & mid-track loudness jumps during AutoMix:** Disarmed `IncomingB` audio taps cleanly on manual skips and queue resets, guarded silent-start recovery during active overlaps, and added a 180 ms smooth cosine disarm ramp (`TapTransitionDsp::soft_disarm`).
- **192 kHz audio dropouts and micro-cuts:** Expanded shared-mode WASAPI buffer duration from 10 ms to a 50 ms jitter cushion, raised `AMPLibraryAgent.exe` to `ABOVE_NORMAL_PRIORITY_CLASS`, boosted CoreMedia audio tap threads to `THREAD_PRIORITY_HIGHEST`, and reduced redundant background CoreMedia/SQLite polling.
- **False-positive Safe Mode lockouts:** Fixed `betteram-host` falsely tripping the 2-strike Safe Mode gate on transient Microsoft Store MSIX activations of Apple Music.

### Changed
- **Built-in always-on bug fixes:** Removed the **Silent-Start Audio Fix** toggle from **Playback & Effects** and starter bundle cards so all Apple Music Windows audio fixes (silent starts, 192 kHz dropouts, and volume-reset protection) run automatically in the background with zero configuration.

### Security & Release
- Added [CODE_SIGNING_POLICY.md](CODE_SIGNING_POLICY.md), [SECURITY.md](SECURITY.md), and separated build/sign GitHub release workflows for SignPath Foundation code signing.

## [1.0.0] - 2026-12-26

### Added
- **57 curated themes** with animated theme transitions, full sidebar and MiniPlayer theming, Liquid Glass material styling, custom accents, and WCAG contrast verification.
- **Native dual-deck DJ AutoMix** with beat-matched transitions, Mix Now, harmonic key-lock, smart outro trimming, and Dolby Atmos awareness.
- **10-band studio EQ & AutoEQ library** with real-time WASAPI DSP, per-device EQ profiles, and 50+ live sound effects (Slowed + Reverb, Nightcore, 8D Audio, Vinyl Warmth, Sub-Bass Boost, Auto Volume Leveler, Atmos Loudness Leveler, and more).
- **BetterAM Sing (AI Karaoke):** Real-time DirectML GPU vocal separation, zero-tempo key transpose, and live microphone sing-along with pitch feedback.
- **Live Cinema Visualizer** (`Ctrl+Alt+V`) with Cinema Bars, Radial Halo, Oscilloscope Ribbon, and Lyrics Cinema modes that automatically match the active theme.
- **Floating Desktop Lyrics** with automatic width adaptation for short and long lines, RTL language support, and click-through lock.
- **Native Windows installer & supervisor** (`betteram-setup.exe`, `betteram-host.exe`) with 2-strike Safe Mode recovery, automatic logon attach, global hotkeys, system tray, Discord Rich Presence, Last.fm scrobbling, and GitHub release update checks.

[Unreleased]: https://github.com/XoreDev/BetterAM/compare/v1.0.0...HEAD
[1.0.0]: https://github.com/XoreDev/BetterAM/releases/tag/v1.0.0
