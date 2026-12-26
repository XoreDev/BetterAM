#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

namespace betteram::runtime {

// High-speed 30 ms event-driven playback controller running inside AppleMusic.exe:
// 1. Silent-Start Audio Fix: reads zero-lag PCM peak directly from AMPLibraryAgent.exe
//    (audio_live.shm) + WASAPI fallback; triggers proven Pause->20ms->Play->0:00 wakeup
//    at ~90 ms (with 280 ms & 650 ms fallbacks) so songs start from exact 0:00 with zero
//    missed intro.
// 2. Live AutoMix: performs real-time DJ outro fade-out via AMPLibraryAgent's sample-accurate
//    WASAPI gain envelope, cues next song via SMTC TrySkipNextAsync(), and smoothly blooms
//    the next track in.
// 3. Skip Silent Intros & Bedtime Sleep Timer: live dead-air outro skip and gentle sleep fade.
class SilentStartFix {
public:
    using LogCallback = std::function<void(const std::string&)>;

    explicit SilentStartFix(std::filesystem::path data_root = {}, LogCallback on_log = {});
    ~SilentStartFix();

    SilentStartFix(const SilentStartFix&) = delete;
    SilentStartFix& operator=(const SilentStartFix&) = delete;

    void start();
    void stop();

    void set_enabled(bool enabled) noexcept;
    [[nodiscard]] bool is_enabled() const noexcept;

    void set_automix_enabled(bool enabled) noexcept;
    void set_skip_intros_enabled(bool enabled) noexcept;
    void set_sleep_timer_enabled(bool enabled) noexcept;
    void set_effects_mask(std::uint64_t mask) noexcept;

    [[nodiscard]] std::uint32_t rescued_count() const noexcept;
    [[nodiscard]] std::uint32_t automix_transitions_count() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace betteram::runtime
