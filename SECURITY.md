# Security Policy

## Supported Versions

Only the latest release on the `main` branch receives security updates.

## Reporting a Vulnerability

Please do **not** open a public GitHub issue for security vulnerabilities.

Instead, use **GitHub Private Vulnerability Reporting** (`Security -> Advisories -> Report a vulnerability`) in this repository with:

1. A clear description of the vulnerability and affected component (`betteram-host`, `betteram-runtime`, `betteram-setup`, `betteram` CLI, installer, or updater).
2. Minimal reproduction steps or proof of concept.
3. Any suggested remediation.

## Security Architecture Highlights

- **Per-user, non-admin installation:** BetterAM installs strictly under the current user's profile and never modifies Apple Music's MSIX package files on disk.
- **2-strike Safe Mode gate:** If Apple Music fails to start cleanly twice in a row, `betteram-host.exe` automatically disables runtime loading so stock Apple Music always remains usable.
- **Sandboxed shaders:** Custom HLSL shaders are statically validated by `shader_guard` before D3D compilation to block `#include` directives and disallowed intrinsics.
- **Scoped updater:** `src/win/updater.cpp` restricts release checks and downloads to `https://github.com/XoreDev/BetterAM/` and verifies integrity before applying updates.
- **Zero telemetry:** All listening stats, bookmarks, and preferences are stored locally in SQLite under the user's local profile with no analytics or tracking endpoints.

For binary signing details and provenance rules, see [CODE_SIGNING_POLICY.md](CODE_SIGNING_POLICY.md).
