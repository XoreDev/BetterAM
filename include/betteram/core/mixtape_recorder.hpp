#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

namespace betteram::core {

struct MixtapeStatus {
    bool is_recording{false};
    std::string output_path;
    double elapsed_sec{0.0};
    std::uint64_t bytes_written{0};
    std::uint64_t dropped_frames{0};
    float peak_db{-96.0f};
    std::uint32_t sample_rate_hz{0};
    std::uint32_t channels{0};
};

// Lock-free 24-bit signed little-endian PCM WAV recorder designed for real-time
// WASAPI audio callbacks. push_interleaved_f32() performs zero heap allocations,
// zero mutex locking, and zero disk I/O; a dedicated background writer thread
// drains the SPSC ring buffer, applies TPDF dither + clamp, and writes/patches
// a standard RIFF/WAVE file.
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324) // Intentional cache-line padding to prevent false sharing
#endif
class MixtapeRecorder {
public:
    static constexpr std::size_t kRingCapacitySamples = std::size_t{1} << 20; // 1,048,576 floats (~4 MiB, >10s stereo @ 48 kHz)
    static constexpr std::size_t kRingMask = kRingCapacitySamples - 1u;

    MixtapeRecorder();
    ~MixtapeRecorder();

    MixtapeRecorder(const MixtapeRecorder&) = delete;
    MixtapeRecorder& operator=(const MixtapeRecorder&) = delete;
    MixtapeRecorder(MixtapeRecorder&&) = delete;
    MixtapeRecorder& operator=(MixtapeRecorder&&) = delete;

    [[nodiscard]] static std::filesystem::path default_recordings_dir();
    [[nodiscard]] static std::filesystem::path make_timestamped_wav_path(
        const std::filesystem::path& dir = {},
        std::string_view prefix = "BetterAM_Mix");

    bool start(
        const std::filesystem::path& output_wav_path,
        std::uint32_t sample_rate_hz,
        std::uint32_t channels,
        std::string* error_out = nullptr);

    void stop();

    [[nodiscard]] bool is_recording() const noexcept;

    // Real-time safe audio-thread entry point: lock-free, allocation-free, I/O-free.
    // Automatically downmixes or passthrough-adapts if input channel count differs
    // from the active WAV channel count.
    void push_interleaved_f32(
        const float* samples,
        std::size_t frame_count,
        std::uint32_t channels,
        std::uint32_t sample_rate_hz) noexcept;

    [[nodiscard]] MixtapeStatus status() const;

private:
    void writer_loop();
    void finalize_wav_header();

    std::unique_ptr<float[]> ring_;

    alignas(64) std::atomic<std::size_t> head_{0};
    alignas(64) std::atomic<std::size_t> tail_{0};

    alignas(64) std::atomic<bool> accepting_audio_{false};
    std::atomic<bool> is_recording_{false};
    std::atomic<bool> writer_stop_requested_{false};
    std::atomic<std::uint32_t> active_pushes_{0};

    std::atomic<std::uint32_t> target_sample_rate_{0};
    std::atomic<std::uint32_t> target_channels_{0};

    std::atomic<std::uint64_t> frames_written_{0};
    std::atomic<std::uint64_t> bytes_written_{0};
    std::atomic<std::uint64_t> dropped_frames_{0};
    std::atomic<float> peak_db_{-96.0f};

    mutable std::mutex control_mutex_;
    std::string output_path_;
    std::ofstream file_;
    std::uint64_t data_bytes_written_{0};
    std::thread writer_thread_;
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif

} // namespace betteram::core
