#include "betteram/core/mixtape_recorder.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <vector>

namespace betteram::core {

namespace {

constexpr std::uint32_t kWavHeaderSize = 44u;
constexpr std::uint32_t kBytesPerSample24 = 3u;
constexpr std::uint64_t kMaxWavDataBytes = 0xFFFFF000ULL;
constexpr std::size_t kDrainBatchFrames = 4096u;
constexpr float kMinPeakDb = -96.0f;
constexpr float kInvSqrt2 = 0.7071067811865475244f;

std::string env_var_string(const char* name) {
#ifdef _MSC_VER
    char* buf = nullptr;
    std::size_t len = 0u;
    if (_dupenv_s(&buf, &len, name) != 0 || buf == nullptr) {
        return {};
    }
    std::string out(buf);
    std::free(buf);
    return out;
#else
    const char* val = std::getenv(name);
    return (val != nullptr) ? std::string(val) : std::string{};
#endif
}

std::string sanitize_prefix(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (char ch : raw) {
        const auto u = static_cast<unsigned char>(ch);
        if (std::isalnum(u) != 0 || ch == '_' || ch == '-') {
            out.push_back(ch);
        } else if (ch == ' ') {
            out.push_back('_');
        }
    }
    if (out.empty()) {
        out = "BetterAM_Mix";
    }
    return out;
}

std::tm current_local_tm() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm_val{};
#ifdef _MSC_VER
    localtime_s(&tm_val, &tt);
#else
    localtime_r(&tt, &tm_val);
#endif
    return tm_val;
}

void store_le16(std::uint8_t* dst, std::uint16_t v) noexcept {
    dst[0] = static_cast<std::uint8_t>(v & 0xFFu);
    dst[1] = static_cast<std::uint8_t>((v >> 8u) & 0xFFu);
}

void store_le32(std::uint8_t* dst, std::uint32_t v) noexcept {
    dst[0] = static_cast<std::uint8_t>(v & 0xFFu);
    dst[1] = static_cast<std::uint8_t>((v >> 8u) & 0xFFu);
    dst[2] = static_cast<std::uint8_t>((v >> 16u) & 0xFFu);
    dst[3] = static_cast<std::uint8_t>((v >> 24u) & 0xFFu);
}

std::array<std::uint8_t, kWavHeaderSize> make_pcm24_wav_header(
    std::uint32_t sample_rate_hz,
    std::uint32_t channels,
    std::uint32_t data_bytes) noexcept {
    std::array<std::uint8_t, kWavHeaderSize> hdr{};
    const std::uint16_t num_channels = static_cast<std::uint16_t>(channels);
    const std::uint16_t block_align = static_cast<std::uint16_t>(channels * kBytesPerSample24);
    const std::uint32_t byte_rate = sample_rate_hz * static_cast<std::uint32_t>(block_align);
    const std::uint32_t riff_size = 36u + data_bytes;

    hdr[0] = 'R';
    hdr[1] = 'I';
    hdr[2] = 'F';
    hdr[3] = 'F';
    store_le32(hdr.data() + 4u, riff_size);
    hdr[8] = 'W';
    hdr[9] = 'A';
    hdr[10] = 'V';
    hdr[11] = 'E';

    hdr[12] = 'f';
    hdr[13] = 'm';
    hdr[14] = 't';
    hdr[15] = ' ';
    store_le32(hdr.data() + 16u, 16u);
    store_le16(hdr.data() + 20u, 1u); // WAVE_FORMAT_PCM
    store_le16(hdr.data() + 22u, num_channels);
    store_le32(hdr.data() + 24u, sample_rate_hz);
    store_le32(hdr.data() + 28u, byte_rate);
    store_le16(hdr.data() + 32u, block_align);
    store_le16(hdr.data() + 34u, 24u); // 24-bit signed PCM

    hdr[36] = 'd';
    hdr[37] = 'a';
    hdr[38] = 't';
    hdr[39] = 'a';
    store_le32(hdr.data() + 40u, data_bytes);
    return hdr;
}

// Fast deterministic PRNG for TPDF dither (zero allocation, 64-bit state).
class FastDitherRng {
public:
    explicit FastDitherRng(std::uint64_t seed = 0x9E3779B97F4A7C15ULL) noexcept
        : state_(seed != 0ULL ? seed : 0x9E3779B97F4A7C15ULL) {}

    // Returns triangular PDF value in (-1.0, +1.0) with 0 mean (1 LSB TPDF dither).
    double next_tpdf() noexcept {
        return next_unit() - next_unit();
    }

private:
    double next_unit() noexcept {
        std::uint64_t x = state_;
        x ^= x >> 12u;
        x ^= x << 25u;
        x ^= x >> 27u;
        state_ = x;
        const std::uint64_t mixed = x * 0x2545F4914F6CDD1DULL;
        // Top 53 bits converted to double in [0.0, 1.0).
        constexpr double kInv2Pow53 = 1.0 / 9007199254740992.0;
        return static_cast<double>(mixed >> 11u) * kInv2Pow53;
    }

    std::uint64_t state_;
};

float linear_peak_to_dbfs(float peak_linear) noexcept {
    if (!(peak_linear > 1e-6f)) {
        return kMinPeakDb;
    }
    const float db = 20.0f * std::log10(peak_linear);
    return std::clamp(db, kMinPeakDb, 0.0f);
}

} // namespace

MixtapeRecorder::MixtapeRecorder()
    : ring_(std::make_unique<float[]>(kRingCapacitySamples)) {}

MixtapeRecorder::~MixtapeRecorder() {
    stop();
}

std::filesystem::path MixtapeRecorder::default_recordings_dir() {
    std::string home = env_var_string("USERPROFILE");
    if (home.empty()) {
        home = env_var_string("HOME");
    }
    if (home.empty()) {
        return std::filesystem::path(".betteram") / "recordings";
    }
    return std::filesystem::path(home) / ".betteram" / "recordings";
}

std::filesystem::path MixtapeRecorder::make_timestamped_wav_path(
    const std::filesystem::path& dir,
    std::string_view prefix) {
    const std::filesystem::path target_dir = dir.empty() ? default_recordings_dir() : dir;
    const std::string clean_prefix = sanitize_prefix(prefix);
    const std::tm tm_now = current_local_tm();

    std::ostringstream oss;
    oss << clean_prefix << '_'
        << std::setfill('0')
        << std::setw(4) << (tm_now.tm_year + 1900)
        << std::setw(2) << (tm_now.tm_mon + 1)
        << std::setw(2) << tm_now.tm_mday
        << '_'
        << std::setw(2) << tm_now.tm_hour
        << std::setw(2) << tm_now.tm_min
        << std::setw(2) << tm_now.tm_sec;
    const std::string stem = oss.str();

    std::error_code ec;
    std::filesystem::path candidate = target_dir / (stem + ".wav");
    if (!std::filesystem::exists(candidate, ec)) {
        return candidate;
    }

    for (int suffix = 1; suffix <= 999; ++suffix) {
        std::ostringstream s2;
        s2 << stem << '_' << std::setfill('0') << std::setw(2) << suffix << ".wav";
        candidate = target_dir / s2.str();
        if (!std::filesystem::exists(candidate, ec)) {
            return candidate;
        }
    }
    return target_dir / (stem + "_extra.wav");
}

bool MixtapeRecorder::start(
    const std::filesystem::path& output_wav_path,
    std::uint32_t sample_rate_hz,
    std::uint32_t channels,
    std::string* error_out) {
    std::lock_guard<std::mutex> lock(control_mutex_);

    auto set_error = [&](std::string msg) {
        if (error_out != nullptr) {
            *error_out = std::move(msg);
        }
    };

    if (is_recording_.load(std::memory_order_acquire) || writer_thread_.joinable()) {
        set_error("MixtapeRecorder is already recording.");
        return false;
    }
    if (output_wav_path.empty()) {
        set_error("Output WAV path must not be empty.");
        return false;
    }
    if (sample_rate_hz < 8000u || sample_rate_hz > 384000u) {
        set_error("Unsupported sample rate: " + std::to_string(sample_rate_hz) + " Hz.");
        return false;
    }
    if (channels < 1u || channels > 8u) {
        set_error("Unsupported channel count: " + std::to_string(channels) + ".");
        return false;
    }

    const std::filesystem::path parent = output_wav_path.parent_path();
    if (!parent.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            set_error("Failed to create recordings directory: " + ec.message());
            return false;
        }
    }

    file_.close();
    file_.clear();
    file_.open(output_wav_path, std::ios::binary | std::ios::out | std::ios::trunc);
    if (!file_.is_open()) {
        set_error("Failed to open WAV file for writing: " + output_wav_path.string());
        return false;
    }

    const auto init_header = make_pcm24_wav_header(sample_rate_hz, channels, 0u);
    file_.write(reinterpret_cast<const char*>(init_header.data()), static_cast<std::streamsize>(init_header.size()));
    if (!file_.good()) {
        file_.close();
        set_error("Failed to write initial WAV header: " + output_wav_path.string());
        return false;
    }

    // Ensure no audio callback is mid-push before resetting SPSC cursors.
    accepting_audio_.store(false, std::memory_order_release);
    while (active_pushes_.load(std::memory_order_acquire) != 0u) {
        std::this_thread::yield();
    }

    head_.store(0u, std::memory_order_relaxed);
    tail_.store(0u, std::memory_order_relaxed);
    target_sample_rate_.store(sample_rate_hz, std::memory_order_relaxed);
    target_channels_.store(channels, std::memory_order_relaxed);
    frames_written_.store(0u, std::memory_order_relaxed);
    bytes_written_.store(kWavHeaderSize, std::memory_order_relaxed);
    dropped_frames_.store(0u, std::memory_order_relaxed);
    peak_db_.store(kMinPeakDb, std::memory_order_relaxed);
    data_bytes_written_ = 0u;
    output_path_ = output_wav_path.string();

    writer_stop_requested_.store(false, std::memory_order_release);
    is_recording_.store(true, std::memory_order_release);
    accepting_audio_.store(true, std::memory_order_release);

    writer_thread_ = std::thread(&MixtapeRecorder::writer_loop, this);
    return true;
}

void MixtapeRecorder::stop() {
    std::lock_guard<std::mutex> lock(control_mutex_);

    accepting_audio_.store(false, std::memory_order_release);
    while (active_pushes_.load(std::memory_order_acquire) != 0u) {
        std::this_thread::yield();
    }

    writer_stop_requested_.store(true, std::memory_order_release);
    if (writer_thread_.joinable()) {
        writer_thread_.join();
    }

    if (file_.is_open()) {
        finalize_wav_header();
        file_.flush();
        file_.close();
    }

    is_recording_.store(false, std::memory_order_release);
}

bool MixtapeRecorder::is_recording() const noexcept {
    return is_recording_.load(std::memory_order_acquire);
}

void MixtapeRecorder::push_interleaved_f32(
    const float* samples,
    std::size_t frame_count,
    std::uint32_t channels,
    std::uint32_t sample_rate_hz) noexcept {
    (void)sample_rate_hz;
    if (samples == nullptr || frame_count == 0u || channels == 0u) {
        return;
    }
    if (!accepting_audio_.load(std::memory_order_acquire)) {
        return;
    }

    active_pushes_.fetch_add(1u, std::memory_order_acq_rel);
    if (!accepting_audio_.load(std::memory_order_acquire)) {
        active_pushes_.fetch_sub(1u, std::memory_order_release);
        return;
    }

    const std::uint32_t target_ch = target_channels_.load(std::memory_order_relaxed);
    if (target_ch == 0u) {
        active_pushes_.fetch_sub(1u, std::memory_order_release);
        return;
    }

    const std::size_t head = head_.load(std::memory_order_relaxed);
    const std::size_t tail = tail_.load(std::memory_order_acquire);
    const std::size_t used_samples = head - tail;
    const std::size_t free_samples = (used_samples <= kRingCapacitySamples)
                                         ? (kRingCapacitySamples - used_samples)
                                         : 0u;
    const std::size_t free_frames = free_samples / static_cast<std::size_t>(target_ch);
    const std::size_t frames_to_write = std::min(frame_count, free_frames);

    if (frames_to_write < frame_count) {
        dropped_frames_.fetch_add(
            static_cast<std::uint64_t>(frame_count - frames_to_write),
            std::memory_order_relaxed);
    }

    if (frames_to_write > 0u) {
        if (channels == target_ch) {
            const std::size_t total_samples = frames_to_write * static_cast<std::size_t>(target_ch);
            const std::size_t start_idx = head & kRingMask;
            const std::size_t first_chunk = std::min(total_samples, kRingCapacitySamples - start_idx);
            std::memcpy(ring_.get() + start_idx, samples, first_chunk * sizeof(float));
            if (total_samples > first_chunk) {
                std::memcpy(ring_.get(), samples + first_chunk, (total_samples - first_chunk) * sizeof(float));
            }
        } else {
            std::size_t write_cursor = head;
            for (std::size_t f = 0u; f < frames_to_write; ++f) {
                const float* in_frame = samples + f * static_cast<std::size_t>(channels);
                if (target_ch == 2u) {
                    float left = 0.0f;
                    float right = 0.0f;
                    if (channels == 1u) {
                        left = in_frame[0];
                        right = in_frame[0];
                    } else if (channels >= 6u) {
                        // Standard ITU-R BS.775 5.1 / 7.1 surround downmix to stereo.
                        const float fc = in_frame[2];
                        const float sl = in_frame[4];
                        const float sr = in_frame[5];
                        left = in_frame[0] + kInvSqrt2 * fc + kInvSqrt2 * sl;
                        right = in_frame[1] + kInvSqrt2 * fc + kInvSqrt2 * sr;
                        if (channels >= 8u) {
                            left += kInvSqrt2 * in_frame[6];
                            right += kInvSqrt2 * in_frame[7];
                        }
                    } else if (channels == 4u) {
                        // Quadraphonic (FL, FR, RL, RR) downmix to stereo.
                        left = in_frame[0] + kInvSqrt2 * in_frame[2];
                        right = in_frame[1] + kInvSqrt2 * in_frame[3];
                    } else if (channels >= 3u) {
                        const float fc = in_frame[2];
                        left = in_frame[0] + kInvSqrt2 * fc;
                        right = in_frame[1] + kInvSqrt2 * fc;
                        if (channels >= 5u) {
                            left += kInvSqrt2 * in_frame[3];
                            right += kInvSqrt2 * in_frame[4];
                        }
                    }
                    ring_[write_cursor & kRingMask] = left;
                    ++write_cursor;
                    ring_[write_cursor & kRingMask] = right;
                    ++write_cursor;
                } else if (target_ch == 1u) {
                    float sum = 0.0f;
                    for (std::uint32_t c = 0u; c < channels; ++c) {
                        sum += in_frame[c];
                    }
                    ring_[write_cursor & kRingMask] = sum / static_cast<float>(channels);
                    ++write_cursor;
                } else {
                    const std::uint32_t copy_ch = std::min(channels, target_ch);
                    for (std::uint32_t c = 0u; c < copy_ch; ++c) {
                        ring_[write_cursor & kRingMask] = in_frame[c];
                        ++write_cursor;
                    }
                    for (std::uint32_t c = copy_ch; c < target_ch; ++c) {
                        ring_[write_cursor & kRingMask] = 0.0f;
                        ++write_cursor;
                    }
                }
            }
        }

        head_.store(head + frames_to_write * static_cast<std::size_t>(target_ch), std::memory_order_release);
    }

    active_pushes_.fetch_sub(1u, std::memory_order_release);
}

MixtapeStatus MixtapeRecorder::status() const {
    MixtapeStatus st{};
    {
        std::lock_guard<std::mutex> lock(control_mutex_);
        st.output_path = output_path_;
    }
    st.is_recording = is_recording_.load(std::memory_order_acquire);
    st.sample_rate_hz = target_sample_rate_.load(std::memory_order_relaxed);
    st.channels = target_channels_.load(std::memory_order_relaxed);
    st.bytes_written = bytes_written_.load(std::memory_order_relaxed);
    st.dropped_frames = dropped_frames_.load(std::memory_order_relaxed);
    st.peak_db = peak_db_.load(std::memory_order_relaxed);

    const std::uint64_t frames = frames_written_.load(std::memory_order_relaxed);
    if (st.sample_rate_hz > 0u) {
        st.elapsed_sec = static_cast<double>(frames) / static_cast<double>(st.sample_rate_hz);
    }
    return st;
}

void MixtapeRecorder::writer_loop() {
    const std::uint32_t channels = target_channels_.load(std::memory_order_relaxed);
    if (channels == 0u) {
        return;
    }

    const std::size_t max_batch_samples = kDrainBatchFrames * static_cast<std::size_t>(channels);
    std::vector<float> float_scratch(max_batch_samples, 0.0f);
    std::vector<std::uint8_t> pcm_scratch(max_batch_samples * kBytesPerSample24, 0u);
    FastDitherRng rng{};
    float smoothed_peak = 0.0f;

    for (;;) {
        const std::size_t tail = tail_.load(std::memory_order_relaxed);
        const std::size_t head = head_.load(std::memory_order_acquire);
        const std::size_t avail_samples = head - tail;
        const std::size_t avail_frames = avail_samples / static_cast<std::size_t>(channels);

        if (avail_frames == 0u) {
            if (writer_stop_requested_.load(std::memory_order_acquire)) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
            continue;
        }

        const std::size_t batch_frames = std::min(avail_frames, kDrainBatchFrames);
        const std::size_t batch_samples = batch_frames * static_cast<std::size_t>(channels);

        const std::size_t start_idx = tail & kRingMask;
        const std::size_t first_chunk = std::min(batch_samples, kRingCapacitySamples - start_idx);
        std::memcpy(float_scratch.data(), ring_.get() + start_idx, first_chunk * sizeof(float));
        if (batch_samples > first_chunk) {
            std::memcpy(
                float_scratch.data() + first_chunk,
                ring_.get(),
                (batch_samples - first_chunk) * sizeof(float));
        }

        tail_.store(tail + batch_samples, std::memory_order_release);

        float chunk_peak = 0.0f;
        std::uint8_t* dst = pcm_scratch.data();
        for (std::size_t i = 0u; i < batch_samples; ++i) {
            const float raw = float_scratch[i];
            const float clamped = std::isfinite(raw) ? std::clamp(raw, -1.0f, 1.0f) : 0.0f;
            chunk_peak = std::max(chunk_peak, std::abs(clamped));

            const double dithered = static_cast<double>(clamped) * 8388607.0 + rng.next_tpdf();
            const long long rounded = std::llround(dithered);
            const std::int32_t q24 = static_cast<std::int32_t>(std::clamp(rounded, -8388608LL, 8388607LL));
            const std::uint32_t u = static_cast<std::uint32_t>(q24);

            dst[0] = static_cast<std::uint8_t>(u & 0xFFu);
            dst[1] = static_cast<std::uint8_t>((u >> 8u) & 0xFFu);
            dst[2] = static_cast<std::uint8_t>((u >> 16u) & 0xFFu);
            dst += kBytesPerSample24;
        }

        smoothed_peak = std::max(chunk_peak, smoothed_peak * 0.90f);
        peak_db_.store(linear_peak_to_dbfs(smoothed_peak), std::memory_order_relaxed);

        const std::uint64_t batch_bytes = static_cast<std::uint64_t>(batch_samples) * kBytesPerSample24;
        if (file_.is_open() && file_.good() && (data_bytes_written_ + batch_bytes) <= kMaxWavDataBytes) {
            file_.write(
                reinterpret_cast<const char*>(pcm_scratch.data()),
                static_cast<std::streamsize>(batch_bytes));
            if (file_.good()) {
                data_bytes_written_ += batch_bytes;
                frames_written_.fetch_add(static_cast<std::uint64_t>(batch_frames), std::memory_order_relaxed);
                bytes_written_.store(static_cast<std::uint64_t>(kWavHeaderSize) + data_bytes_written_, std::memory_order_relaxed);
            }
        }
    }
}

void MixtapeRecorder::finalize_wav_header() {
    if (!file_.is_open()) {
        return;
    }
    const std::uint32_t data_bytes = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(data_bytes_written_, kMaxWavDataBytes));
    const std::uint32_t riff_size = 36u + data_bytes;

    std::array<std::uint8_t, 4u> le{};
    file_.clear();

    store_le32(le.data(), riff_size);
    file_.seekp(4, std::ios::beg);
    file_.write(reinterpret_cast<const char*>(le.data()), 4);

    store_le32(le.data(), data_bytes);
    file_.seekp(40, std::ios::beg);
    file_.write(reinterpret_cast<const char*>(le.data()), 4);
}

} // namespace betteram::core
