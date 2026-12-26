#include "betteram/core/autoeq_importer.hpp"
#include "betteram/core/mixtape_recorder.hpp"
#include "test_framework.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <numbers>
#include <string>
#include <unordered_set>
#include <vector>

namespace {

using namespace betteram::core;

constexpr double kTwoPi = 2.0 * std::numbers::pi_v<double>;

std::uint16_t read_le16(const std::vector<std::uint8_t>& buf, std::size_t off) noexcept {
    return static_cast<std::uint16_t>(
        static_cast<std::uint16_t>(buf[off]) |
        (static_cast<std::uint16_t>(buf[off + 1u]) << 8u));
}

std::uint32_t read_le32(const std::vector<std::uint8_t>& buf, std::size_t off) noexcept {
    return static_cast<std::uint32_t>(buf[off]) |
           (static_cast<std::uint32_t>(buf[off + 1u]) << 8u) |
           (static_cast<std::uint32_t>(buf[off + 2u]) << 16u) |
           (static_cast<std::uint32_t>(buf[off + 3u]) << 24u);
}

std::int32_t decode_pcm24_le(const std::vector<std::uint8_t>& buf, std::size_t off) noexcept {
    const std::uint32_t raw =
        static_cast<std::uint32_t>(buf[off]) |
        (static_cast<std::uint32_t>(buf[off + 1u]) << 8u) |
        (static_cast<std::uint32_t>(buf[off + 2u]) << 16u);
    // Sign-extend 24-bit two's complement to 32-bit signed integer.
    const std::uint32_t extended = (raw & 0x00800000u) != 0u ? (raw | 0xFF000000u) : raw;
    return static_cast<std::int32_t>(extended);
}

std::vector<std::uint8_t> read_binary_file(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    BETTERAM_CHECK(ifs.is_open());
    const std::streamoff size = ifs.tellg();
    BETTERAM_CHECK(size >= 0);
    ifs.seekg(0, std::ios::beg);
    std::vector<std::uint8_t> data(static_cast<std::size_t>(size), 0u);
    if (size > 0) {
        ifs.read(reinterpret_cast<char*>(data.data()), size);
        BETTERAM_CHECK(ifs.good());
    }
    return data;
}

} // namespace

// ============================================================================
// 1. Lock-Free 24-bit PCM WAV Mix Tape Recorder
// ============================================================================

BETTERAM_TEST(mixtape_recorder_24bit_stereo_48khz_sine_wave) {
    namespace fs = std::filesystem;
    const fs::path tmp_root = fs::temp_directory_path() / "betteram_test_mixtape_wav";
    std::error_code ec;
    fs::remove_all(tmp_root, ec);
    fs::create_directories(tmp_root, ec);

    const fs::path wav_path = MixtapeRecorder::make_timestamped_wav_path(tmp_root, "TestMix");
    BETTERAM_CHECK_EQ(wav_path.extension().string(), std::string(".wav"));

    constexpr std::uint32_t kSampleRate = 48000u;
    constexpr std::uint32_t kChannels = 2u;
    constexpr std::size_t kTotalFrames = 24000u; // 0.50 s
    constexpr std::size_t kChunkFrames = 480u;   // 10 ms WASAPI-sized callbacks
    constexpr float kAmpL = 0.50f;
    constexpr float kAmpR = 0.25f;

    std::vector<float> expected(kTotalFrames * kChannels, 0.0f);
    for (std::size_t f = 0u; f < kTotalFrames; ++f) {
        const double t = static_cast<double>(f) / static_cast<double>(kSampleRate);
        expected[f * 2u] = kAmpL * static_cast<float>(std::sin(kTwoPi * 440.0 * t));
        expected[f * 2u + 1u] = kAmpR * static_cast<float>(std::sin(kTwoPi * 880.0 * t));
    }

    MixtapeRecorder recorder;
    BETTERAM_CHECK(!recorder.is_recording());

    std::string err;
    BETTERAM_CHECK(recorder.start(wav_path, kSampleRate, kChannels, &err));
    BETTERAM_CHECK(err.empty());
    BETTERAM_CHECK(recorder.is_recording());

    for (std::size_t offset = 0u; offset < kTotalFrames; offset += kChunkFrames) {
        const std::size_t n = std::min(kChunkFrames, kTotalFrames - offset);
        recorder.push_interleaved_f32(
            expected.data() + offset * kChannels,
            n,
            kChannels,
            kSampleRate);
    }

    recorder.stop();
    BETTERAM_CHECK(!recorder.is_recording());

    const MixtapeStatus st = recorder.status();
    BETTERAM_CHECK(!st.is_recording);
    BETTERAM_CHECK_EQ(st.sample_rate_hz, kSampleRate);
    BETTERAM_CHECK_EQ(st.channels, kChannels);
    BETTERAM_CHECK_EQ(st.dropped_frames, 0ULL);
    BETTERAM_CHECK_NEAR(st.elapsed_sec, 0.5, 1e-6);

    constexpr std::uint32_t kExpectedDataBytes = static_cast<std::uint32_t>(kTotalFrames * kChannels * 3u);
    BETTERAM_CHECK_EQ(st.bytes_written, static_cast<std::uint64_t>(44u + kExpectedDataBytes));
    // 0.50 peak linear -> ~ -6.02 dBFS
    BETTERAM_CHECK_NEAR(st.peak_db, 20.0 * std::log10(0.50), 0.25);

    // Validate RIFF/WAVE binary header and decoded 24-bit PCM samples.
    const std::vector<std::uint8_t> bytes = read_binary_file(wav_path);
    BETTERAM_CHECK_EQ(bytes.size(), static_cast<std::size_t>(44u + kExpectedDataBytes));

    BETTERAM_CHECK(bytes[0] == 'R' && bytes[1] == 'I' && bytes[2] == 'F' && bytes[3] == 'F');
    BETTERAM_CHECK_EQ(read_le32(bytes, 4u), 36u + kExpectedDataBytes);
    BETTERAM_CHECK(bytes[8] == 'W' && bytes[9] == 'A' && bytes[10] == 'V' && bytes[11] == 'E');

    BETTERAM_CHECK(bytes[12] == 'f' && bytes[13] == 'm' && bytes[14] == 't' && bytes[15] == ' ');
    BETTERAM_CHECK_EQ(read_le32(bytes, 16u), std::uint32_t{16u});
    BETTERAM_CHECK_EQ(read_le16(bytes, 20u), std::uint16_t{1u}); // WAVE_FORMAT_PCM
    BETTERAM_CHECK_EQ(read_le16(bytes, 22u), std::uint16_t{2u}); // stereo
    BETTERAM_CHECK_EQ(read_le32(bytes, 24u), std::uint32_t{48000u});
    BETTERAM_CHECK_EQ(read_le32(bytes, 28u), std::uint32_t{48000u * 2u * 3u});
    BETTERAM_CHECK_EQ(read_le16(bytes, 32u), std::uint16_t{6u});
    BETTERAM_CHECK_EQ(read_le16(bytes, 34u), std::uint16_t{24u}); // 24-bit

    BETTERAM_CHECK(bytes[36] == 'd' && bytes[37] == 'a' && bytes[38] == 't' && bytes[39] == 'a');
    BETTERAM_CHECK_EQ(read_le32(bytes, 40u), kExpectedDataBytes);

    double max_abs_l = 0.0;
    double max_abs_r = 0.0;
    double max_sample_err = 0.0;
    for (std::size_t f = 0u; f < kTotalFrames; ++f) {
        const std::size_t base = 44u + f * 6u;
        const double decoded_l = static_cast<double>(decode_pcm24_le(bytes, base)) / 8388607.0;
        const double decoded_r = static_cast<double>(decode_pcm24_le(bytes, base + 3u)) / 8388607.0;
        max_abs_l = std::max(max_abs_l, std::abs(decoded_l));
        max_abs_r = std::max(max_abs_r, std::abs(decoded_r));
        max_sample_err = std::max(max_sample_err, std::abs(decoded_l - static_cast<double>(expected[f * 2u])));
        max_sample_err = std::max(max_sample_err, std::abs(decoded_r - static_cast<double>(expected[f * 2u + 1u])));
    }

    BETTERAM_CHECK_NEAR(max_abs_l, static_cast<double>(kAmpL), 1e-4);
    BETTERAM_CHECK_NEAR(max_abs_r, static_cast<double>(kAmpR), 1e-4);
    // 24-bit + 1-LSB TPDF dither error is strictly < 2 LSB (~2.4e-7).
    BETTERAM_CHECK(max_sample_err < 1e-5);

    fs::remove_all(tmp_root, ec);
}

BETTERAM_TEST(mixtape_recorder_handles_mid_session_channel_adaptation) {
    namespace fs = std::filesystem;
    const fs::path tmp_root = fs::temp_directory_path() / "betteram_test_mixtape_downmix";
    std::error_code ec;
    fs::remove_all(tmp_root, ec);
    fs::create_directories(tmp_root, ec);

    const fs::path wav_path = tmp_root / "downmix_test.wav";
    MixtapeRecorder recorder;
    BETTERAM_CHECK(recorder.start(wav_path, 48000u, 2u));

    // Push 128 mono frames (0.4f) then 128 5.1 surround frames (FL=0.3, FR=0.2, FC=0.0, LFE=0.9, SL=0.0, SR=0.0).
    std::vector<float> mono(128u, 0.4f);
    recorder.push_interleaved_f32(mono.data(), 128u, 1u, 48000u);

    std::vector<float> surround(128u * 6u, 0.0f);
    for (std::size_t f = 0u; f < 128u; ++f) {
        surround[f * 6u + 0u] = 0.3f;
        surround[f * 6u + 1u] = 0.2f;
        surround[f * 6u + 3u] = 0.9f; // LFE not folded into stereo downmix
    }
    recorder.push_interleaved_f32(surround.data(), 128u, 6u, 48000u);

    recorder.stop();

    const MixtapeStatus st = recorder.status();
    BETTERAM_CHECK_EQ(st.dropped_frames, 0ULL);
    BETTERAM_CHECK_EQ(st.bytes_written, static_cast<std::uint64_t>(44u + 256u * 2u * 3u));

    const std::vector<std::uint8_t> bytes = read_binary_file(wav_path);
    const double mono_l = static_cast<double>(decode_pcm24_le(bytes, 44u)) / 8388607.0;
    const double mono_r = static_cast<double>(decode_pcm24_le(bytes, 47u)) / 8388607.0;
    BETTERAM_CHECK_NEAR(mono_l, 0.4, 1e-4);
    BETTERAM_CHECK_NEAR(mono_r, 0.4, 1e-4);

    const std::size_t surr_off = 44u + 128u * 6u;
    const double surr_l = static_cast<double>(decode_pcm24_le(bytes, surr_off)) / 8388607.0;
    const double surr_r = static_cast<double>(decode_pcm24_le(bytes, surr_off + 3u)) / 8388607.0;
    BETTERAM_CHECK_NEAR(surr_l, 0.3, 1e-4);
    BETTERAM_CHECK_NEAR(surr_r, 0.2, 1e-4);

    fs::remove_all(tmp_root, ec);
}

// ============================================================================
// 2. AutoEq / EqualizerAPO Headphone Profile Importer
// ============================================================================

BETTERAM_TEST(autoeq_parametric_single_peaking_and_shelves) {
    // Single 125 Hz +6.0 dB peaking filter -> ISO band[2] (125 Hz) must be within 0.2 dB of +6.0 dB.
    {
        constexpr const char* kText = "Filter 1: ON PK Fc 125 Hz Gain 6.0 dB Q 1.41\n";
        const ImportedEqProfile prof = parse_autoeq_text(kText, "Peak 125 Test");
        BETTERAM_CHECK(prof.ok);
        BETTERAM_CHECK_EQ(prof.format_label, std::string("ParametricEQ"));
        BETTERAM_CHECK_EQ(prof.filter_count, 1);
        BETTERAM_CHECK_NEAR(prof.band_gains_db[2], 6.0, 0.2);
        // Far away at 16 kHz, response should be near 0 dB.
        BETTERAM_CHECK_NEAR(prof.band_gains_db[9], 0.0, 0.2);
        // Auto anti-clipping preamp when Preamp: line is omitted.
        BETTERAM_CHECK_NEAR(prof.preamp_db, -6.0, 0.2);
    }

    // Full EqualizerAPO ParametricEQ with explicit Preamp, LSC, HSC, PK, and OFF filter.
    {
        constexpr const char* kMulti = R"(
# AutoEq.app export for Studio Reference Headphone
Preamp: -6.2 dB
Filter 1: ON LSC Fc 105 Hz Gain 5.0 dB Q 0.71
Filter 2: ON PK Fc 1000 Hz Gain -3.5 dB Q 1.41
Filter 3: ON HSC Fc 8000 Hz Gain 4.0 dB Q 0.71
Filter 4: OFF PK Fc 250 Hz Gain 12.0 dB Q 1.00
)";
        const ImportedEqProfile prof = parse_autoeq_text(kMulti, "Sennheiser HD 650");
        BETTERAM_CHECK(prof.ok);
        BETTERAM_CHECK_EQ(prof.format_label, std::string("ParametricEQ"));
        BETTERAM_CHECK_EQ(prof.filter_count, 3); // OFF filter ignored
        BETTERAM_CHECK_NEAR(prof.preamp_db, -6.2, 1e-4);
        BETTERAM_CHECK_EQ(prof.name, std::string("Sennheiser HD 650"));
        BETTERAM_CHECK(!prof.id.empty());

        // 31 Hz deep in low shelf passband -> close to +5.0 dB
        BETTERAM_CHECK(prof.band_gains_db[0] > 4.0f);
        // 1000 Hz peaking cut -> close to -3.5 dB
        BETTERAM_CHECK_NEAR(prof.band_gains_db[5], -3.5, 0.35);
        // 16000 Hz high shelf passband -> strongly positive
        BETTERAM_CHECK(prof.band_gains_db[9] > 2.5f);
    }
}

BETTERAM_TEST(autoeq_graphiceq_log_interpolation_and_anticlip_preamp) {
    constexpr const char* kGraphic =
        "GraphicEQ: 25 3.2; 40 2.8; 125 1.5; 250 0.0; 1000 -2.0; 4000 1.0; 8000 4.0; 16000 2.0\n";

    const ImportedEqProfile prof = parse_autoeq_text(kGraphic, "GraphicEQ Reference");
    BETTERAM_CHECK(prof.ok);
    BETTERAM_CHECK_EQ(prof.format_label, std::string("GraphicEQ"));
    BETTERAM_CHECK_EQ(prof.filter_count, 8);

    // Log-interpolated 31 Hz between (25, 3.2) and (40, 2.8):
    const double t31 = (std::log(31.0) - std::log(25.0)) / (std::log(40.0) - std::log(25.0));
    const double expected_31 = 3.2 + t31 * (2.8 - 3.2);
    BETTERAM_CHECK_NEAR(prof.band_gains_db[0], expected_31, 0.05);

    // Exact anchor frequencies
    BETTERAM_CHECK_NEAR(prof.band_gains_db[2], 1.5, 0.05);   // 125 Hz
    BETTERAM_CHECK_NEAR(prof.band_gains_db[3], 0.0, 0.05);   // 250 Hz
    BETTERAM_CHECK_NEAR(prof.band_gains_db[5], -2.0, 0.05);  // 1000 Hz
    BETTERAM_CHECK_NEAR(prof.band_gains_db[7], 1.0, 0.05);   // 4000 Hz
    BETTERAM_CHECK_NEAR(prof.band_gains_db[8], 4.0, 0.05);   // 8000 Hz
    BETTERAM_CHECK_NEAR(prof.band_gains_db[9], 2.0, 0.05);   // 16000 Hz

    // Max gain is +4.0 dB -> auto anti-clipping preamp must be -4.0 dB
    BETTERAM_CHECK_NEAR(prof.preamp_db, -4.0, 0.05);

    // Empty / garbage input must fail cleanly
    const ImportedEqProfile bad = parse_autoeq_text("# just comments\nnot an eq file\n", "Bad");
    BETTERAM_CHECK(!bad.ok);
    BETTERAM_CHECK(!bad.error.empty());
}

BETTERAM_TEST(autoeq_starter_template_and_directory_scan) {
    namespace fs = std::filesystem;
    const fs::path tmp_dir = fs::temp_directory_path() / "betteram_test_autoeq_dir";
    std::error_code ec;
    fs::remove_all(tmp_dir, ec);

    // 1. Write starter template
    fs::path created_path;
    BETTERAM_CHECK(write_starter_autoeq_template(tmp_dir, &created_path));
    BETTERAM_CHECK(!created_path.empty());
    BETTERAM_CHECK(fs::exists(created_path, ec));

    const ImportedEqProfile starter = load_autoeq_file(created_path);
    BETTERAM_CHECK(starter.ok);
    BETTERAM_CHECK_EQ(starter.format_label, std::string("ParametricEQ"));
    BETTERAM_CHECK(starter.filter_count >= 3);
    BETTERAM_CHECK_EQ(starter.source_path, created_path.string());

    // 2. Add a GraphicEQ file and an invalid file to the same directory
    {
        std::ofstream ofs(tmp_dir / "Sony_WH1000XM5_GraphicEQ.txt", std::ios::binary);
        ofs << "GraphicEQ: 20 -3.0; 100 -2.0; 1000 0.0; 4000 2.5; 16000 1.5\n";
    }
    {
        std::ofstream ofs(tmp_dir / "corrupt_notes.txt", std::ios::binary);
        ofs << "This is not an AutoEq file.\n";
    }

    const std::vector<ImportedEqProfile> profiles = load_user_eq_profiles_from_dir(tmp_dir);
    BETTERAM_CHECK_EQ(profiles.size(), std::size_t{2u});

    std::unordered_set<std::string> ids;
    bool saw_parametric = false;
    bool saw_graphic = false;
    for (const auto& p : profiles) {
        BETTERAM_CHECK(p.ok);
        BETTERAM_CHECK(ids.insert(p.id).second);
        BETTERAM_CHECK(!p.source_path.empty());
        if (p.format_label == "ParametricEQ") {
            saw_parametric = true;
        } else if (p.format_label == "GraphicEQ") {
            saw_graphic = true;
        }
    }
    BETTERAM_CHECK(saw_parametric);
    BETTERAM_CHECK(saw_graphic);

    fs::remove_all(tmp_dir, ec);
}

int main() {
    return betteram::test::run_all("betteram_test_mixtape_and_autoeq");
}
