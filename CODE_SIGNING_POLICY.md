# Code Signing Policy

Free code signing provided by [SignPath.io](https://signpath.io/), certificate by [SignPath Foundation](https://signpath.org/).

## Scope of Signed Binaries

Official tagged releases (`v*`) built exclusively on GitHub-hosted Windows runners (`windows-latest`) submit the following Better Apple Music (BetterAM) authored binaries to SignPath Foundation for Authenticode signing:

- `BetterAMSetup-<version>.exe` (Inno Setup per-user installer)
- `betteram-host.exe` (Per-user MSIX launch supervisor with Safe Mode gate)
- `betteram-setup.exe` (Native Windows setup and uninstall utility)
- `betteram.exe` (Local CLI utility)
- `betteram-runtime.dll` (WinUI 3 theme, lyrics, visualizer, and audio DSP companion DLL)

Third-party upstream libraries (`sqlite3.dll`, and optional `onnxruntime.dll` / `DirectML.dll`) are never authored or re-signed by BetterAM.

## Build Integrity & Verification

1. All signed artifacts are compiled solely from clean commits in `.github/workflows/release.yml` on GitHub-hosted `windows-latest` runners after the full 25-suite unit test suite (`ctest --test-dir build/release --output-on-failure`) passes.
2. Build and signing jobs are strictly separated: the `build-and-test` job holds read-only repository permissions, while the isolated `sign-release` job executes zero CMake or compiler steps and requires approval in the protected `release` GitHub Environment.
3. Every signed executable and DLL is verified via `Get-AuthenticodeSignature` (`Status == Valid`) and published alongside a post-signing `SHA256SUMS.txt`.

## Privacy & Telemetry

Better Apple Music collects zero telemetry, zero analytics, and zero crash reports. All themes, audio DSP, AutoMix transitions, local AI karaoke processing, and listening statistics run locally on the user's machine. Optional network calls occur only when the user explicitly enables or triggers a feature that requires one:

- Checking for or downloading a BetterAM update from `https://github.com/XoreDev/BetterAM/releases`
- Fetching synced lyrics (LRCLIB / Apple Music) or optional artwork metadata
- Sending Discord Rich Presence (local IPC to the user's Discord client) or optional Last.fm scrobbling when configured by the user
- Downloading optional open-source ONNX karaoke models when triggered by the user

## Team Roles & Accountability

All team members with repository or SignPath access enforce Multi-Factor Authentication (MFA):

- **Authors / Committers:** [@XoreDev](https://github.com/XoreDev) (project maintainer)
- **Reviewers:** [@XoreDev](https://github.com/XoreDev) (reviews all changes prior to release tags)
- **Approvers:** [@XoreDev](https://github.com/XoreDev) (designated in the GitHub `release` environment and SignPath project configuration to approve each signing request)

For security vulnerability reports, see [SECURITY.md](SECURITY.md).
