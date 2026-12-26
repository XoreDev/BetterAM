#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

namespace betteram::win {

inline constexpr std::string_view kOnnxRuntimeDllFilename = "onnxruntime.dll";
inline constexpr std::string_view kVocFtModelFilename = "UVR-MDX-NET-Voc_FT.onnx";
inline constexpr std::string_view kInstHqModelFilename = "UVR-MDX-NET-Inst_HQ_3.onnx";

inline constexpr std::string_view kVocFtPrimaryUrl =
    "https://github.com/TRvlvr/model_repo/releases/download/all_public_uvr_models/UVR-MDX-NET-Voc_FT.onnx";
inline constexpr std::string_view kVocFtFallbackUrl =
    "https://huggingface.co/AI4future/RVC/resolve/0a2c9d94c8bc6c4a2f3780b1131711e7335b8bfa/UVR-MDX-NET-Voc_FT.onnx";
inline constexpr std::string_view kInstHqPrimaryUrl =
    "https://github.com/TRvlvr/model_repo/releases/download/all_public_uvr_models/UVR-MDX-NET-Inst_HQ_3.onnx";

struct SingModelPackStatus {
    std::filesystem::path models_dir;
    bool onnxruntime_ready{false};
    bool voc_ft_ready{false};
    bool inst_hq_ready{false};
    bool downloading{false};
    float download_progress{0.0f}; // 0..1
    std::uint64_t bytes_downloaded{0U};
    std::uint64_t bytes_total{0U};
    std::string status_text;
};

// One-click Neural Sing Model & DirectML Runtime Manager.
// Inspects %USERPROFILE%\.betteram\models (or a custom directory for tests)
// and downloads missing UVR MDX-Net ONNX models via streaming WinHTTP with atomic .tmp rename.
class SingModelManager {
public:
    explicit SingModelManager(std::filesystem::path models_dir = {});
    ~SingModelManager();

    SingModelManager(const SingModelManager&) = delete;
    SingModelManager& operator=(const SingModelManager&) = delete;
    SingModelManager(SingModelManager&&) = delete;
    SingModelManager& operator=(SingModelManager&&) = delete;

    [[nodiscard]] static std::filesystem::path default_models_dir();
    [[nodiscard]] const std::filesystem::path& models_dir() const noexcept;

    [[nodiscard]] SingModelPackStatus inspect_status() const;

    // Downloads missing UVR-MDX-NET-Voc_FT.onnx (and UVR-MDX-NET-Inst_HQ_3.onnx if include_inst_hq is true)
    // on a background thread. Returns false if a download is already in progress.
    bool start_download_async(bool include_inst_hq = false);

    // Cancels any active download immediately, removes partial .tmp files, and joins the worker thread.
    void cancel_download();

    // Alias for clean shutdown teardown (cancels any active download and joins worker).
    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace betteram::win
