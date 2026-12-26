#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace betteram::win {

struct PreviewPcmResult {
    bool ok{false};
    double sample_rate_hz{44100.0};
    std::vector<float> stereo_lr; // interleaved stereo float PCM (capped at first 15 seconds for speed)
    std::string error;
};

// Queries public unauthenticated https://itunes.apple.com/search?term=...&media=music&entity=song&limit=5,
// picks the closest matching title+artist entry with a `previewUrl`, downloads the 30s M4A preview
// in memory via WinHTTP (strict 2500 ms connect/receive timeout), and decodes the first 15 seconds
// to interleaved stereo 32-bit float PCM via Media Foundation IMFSourceReader (SHCreateMemStream ->
// IMFByteStream via MFCreateMFByteStreamOnStream, zero disk temp files). Fails open cleanly if
// offline, timed out, or throttled.
[[nodiscard]] PreviewPcmResult fetch_and_decode_itunes_preview(
    const std::string& title,
    const std::string& artist,
    std::uint32_t timeout_ms = 2500);

class PreviewLookaheadAnalyzer {
public:
    static constexpr std::uint32_t kDefaultTimeoutMs = 2500;
    static constexpr double kDefaultMaxDecodeSeconds = 15.0;

    explicit PreviewLookaheadAnalyzer(
        std::uint32_t default_timeout_ms = kDefaultTimeoutMs,
        double max_decode_seconds = kDefaultMaxDecodeSeconds) noexcept;

    [[nodiscard]] PreviewPcmResult fetch_and_decode(
        const std::string& title,
        const std::string& artist,
        std::uint32_t timeout_ms = 0) const;

    // Decodes an in-memory M4A/AAC/MP3/WAV audio buffer to interleaved stereo 32-bit float PCM
    // using Media Foundation IMFSourceReader over SHCreateMemStream (zero disk temp files).
    [[nodiscard]] static PreviewPcmResult decode_audio_memory(
        const std::uint8_t* data,
        std::size_t size,
        double max_seconds = kDefaultMaxDecodeSeconds,
        std::string_view content_type_hint = {},
        std::string_view origin_name_hint = {});

    // Directly decodes the opening window of a local audio file (e.g. file:// path from Apple's AVCFURLAsset)
    // via Media Foundation IMFSourceReader without any network call or temp files.
    [[nodiscard]] static PreviewPcmResult decode_local_audio_file(
        std::string_view utf8_path,
        double max_seconds = 20.0);

    // RFC 3986 percent-encoding for UTF-8 query strings.
    [[nodiscard]] static std::string url_encode_utf8(std::string_view input);

private:
    std::uint32_t default_timeout_ms_{kDefaultTimeoutMs};
    double max_decode_seconds_{kDefaultMaxDecodeSeconds};
};

} // namespace betteram::win
