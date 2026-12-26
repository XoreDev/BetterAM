# Third-Party Notices

Better Apple Music (BetterAM) uses the following open-source libraries and components. All trademarks belong to their respective owners.

---

## Signalsmith Stretch
- **Source:** https://github.com/Signalsmith-Audio/signalsmith-stretch
- **License:** MIT License
- **Usage:** Real-time pitch-preserving time stretching and key transpose in AutoMix and BetterAM Sing (`third_party/signalsmith-stretch/`).

## ONNX Runtime (C API Headers)
- **Source:** https://github.com/microsoft/onnxruntime
- **License:** MIT License
- **Usage:** Optional GPU-accelerated (DirectML) and CPU neural vocal separation inference for BetterAM Sing (`third_party/onnxruntime/include/`). Pre-trained vocal separation models are downloaded on demand by the user and are not bundled in the repository.

## nlohmann/json
- **Source:** https://github.com/nlohmann/json
- **License:** MIT License
- **Usage:** JSON serialization for themes, extensions, bookmarks, lyrics cache, and GitHub update metadata (via vcpkg).

## SQLite3
- **Source:** https://www.sqlite.org/
- **License:** Public Domain
- **Usage:** Local settings, listening statistics, and track analysis database (`%USERPROFILE%\.betteram\betteram.db`, via vcpkg).

---

## Non-Affiliation Notice
Apple, Apple Music, and Windows are trademarks of Apple Inc. and Microsoft Corporation respectively. Better Apple Music (BetterAM) is an independent open-source project and is not affiliated with, endorsed by, or sponsored by Apple Inc.
