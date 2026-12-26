#pragma once

#include "betteram/core/tokens.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace betteram::core {

enum class WindowKind : std::uint8_t {
    Main = 0,
    FullScreenPlayer = 1,
    MiniPlayer = 2,
};

struct PresenceInput {
    bool window_visible{false};
    bool window_minimized{false};
    bool window_occluded{false};
    bool on_current_desktop{true};
    bool playback_active{false};
    bool reduced_motion{false};
    bool battery_saver{false};
};

// Deterministic zero-idle GPU/UI presence controller.
// Guarantees 0 GPU animation frames/sec when occluded, minimized, off-desktop, paused, or reduced-motion.
class PresenceController {
public:
    void update_window(WindowKind kind, const PresenceInput& state);
    void remove_window(WindowKind kind);
    void set_global_flags(bool playback_active, bool reduced_motion, bool battery_saver);

    [[nodiscard]] bool any_window_seen() const noexcept;
    [[nodiscard]] bool should_animate_gpu() const noexcept;
    [[nodiscard]] bool should_tick_ui() const noexcept;
    [[nodiscard]] std::uint64_t transition_count() const noexcept { return transitions_.load(std::memory_order_acquire); }

private:
    mutable std::mutex mu_;
    std::unordered_map<WindowKind, PresenceInput> windows_;
    bool playback_active_{false};
    bool reduced_motion_{false};
    bool battery_saver_{false};
    std::atomic<std::uint64_t> transitions_{0};
};

// Property binding from a semantic XAML zone to a compiled OKLCH token key.
struct ZoneBinding {
    std::string zone_id;      // e.g. "shell.sidebar", "playbar.surface", "lcd.artist"
    std::string property_key; // e.g. "Background", "Foreground", "BorderBrush"
    std::string token_key;    // e.g. "surface", "ink.secondary", "hairline"
};

struct LiveNodeHandle {
    std::uint64_t node_id{0};
    std::string zone_id;
};

// Abstract per-window WinUI surface adapter bound strictly to ONE UI thread.
class IXamlSurfaceAdapter {
public:
    virtual ~IXamlSurfaceAdapter() = default;

    // Must return the OS thread ID that owns this window's DispatcherQueue.
    [[nodiscard]] virtual std::thread::id owner_thread_id() const noexcept = 0;

    // Read original color before BetterAM mutates it (for 100% clean restoration).
    [[nodiscard]] virtual std::optional<Rgba8> read_brush_color(
        std::uint64_t node_id,
        std::string_view property_key) = 0;

    // Mutate a live brush color in place (zero RequestedTheme Light/Dark toggling).
    virtual bool write_brush_color(
        std::uint64_t node_id,
        std::string_view property_key,
        Rgba8 color) = 0;

    // Restore original color when clearing theme or detaching window.
    virtual bool restore_brush_color(
        std::uint64_t node_id,
        std::string_view property_key,
        Rgba8 original_color) = 0;
};

struct VisualApplyStats {
    std::uint64_t writes_performed{0};
    std::uint64_t writes_skipped_unchanged{0};
    std::uint64_t nodes_restored{0};
    std::uint64_t cross_thread_violations{0};
};

// Isolated per-window visual host bound strictly to one DispatcherQueue / UI thread.
// MainWindow, FullScreenPlayerWindow, and MiniPlayerWindow each own their own instance.
class WindowVisualHost {
public:
    WindowVisualHost(WindowKind kind, std::shared_ptr<IXamlSurfaceAdapter> adapter);
    ~WindowVisualHost();

    WindowVisualHost(const WindowVisualHost&) = delete;
    WindowVisualHost& operator=(const WindowVisualHost&) = delete;

    [[nodiscard]] WindowKind kind() const noexcept { return kind_; }

    // Register semantic bindings (thread-safe configuration before or during run).
    void set_bindings(std::vector<ZoneBinding> bindings);

    // Incremental structural observer notifications (called on the window's UI thread).
    bool on_node_mounted(LiveNodeHandle node);
    bool on_node_unmounted(std::uint64_t node_id);

    // Publish an immutable compiled theme snapshot (callable from ANY thread).
    void publish_snapshot(std::shared_ptr<const CompiledThemeSnapshot> snapshot);

    // Flush coalesced dirty nodes and snapshot changes on the window's owning UI thread.
    // Returns false and increments cross_thread_violations if called from the wrong thread.
    [[nodiscard]] bool flush_on_ui_thread();

    // Restore 100% of original WinUI properties on the owning UI thread (e.g. theme clear / window close).
    [[nodiscard]] bool clear_and_restore_on_ui_thread();

    [[nodiscard]] VisualApplyStats stats() const noexcept;
    [[nodiscard]] std::uint64_t applied_revision() const noexcept {
        return applied_revision_.load(std::memory_order_acquire);
    }

private:
    struct PropertySlotKey {
        std::uint64_t node_id{0};
        std::string property_key;
        bool operator==(const PropertySlotKey&) const noexcept = default;
    };

    struct PropertySlotHash {
        std::size_t operator()(const PropertySlotKey& k) const noexcept {
            const std::size_t h1 = std::hash<std::uint64_t>{}(k.node_id);
            const std::size_t h2 = std::hash<std::string>{}(k.property_key);
            return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
        }
    };

    struct PropertyRecord {
        Rgba8 original_color{};
        Rgba8 last_written_color{};
    };

    [[nodiscard]] bool check_ui_thread() noexcept;

    WindowKind kind_;
    std::shared_ptr<IXamlSurfaceAdapter> adapter_;

    mutable std::mutex config_mu_;
    std::vector<ZoneBinding> bindings_;
    std::shared_ptr<const CompiledThemeSnapshot> pending_snapshot_;
    bool pending_clear_{false};

    // UI-thread-only state (never touched outside owner_thread_id):
    std::unordered_map<std::uint64_t, std::string> live_nodes_;
    std::unordered_set<std::uint64_t> dirty_nodes_;
    std::unordered_map<PropertySlotKey, PropertyRecord, PropertySlotHash> applied_records_;
    std::vector<PropertySlotKey> restore_order_;

    std::atomic<std::uint64_t> applied_revision_{0};
    std::atomic<std::uint64_t> writes_performed_{0};
    std::atomic<std::uint64_t> writes_skipped_{0};
    std::atomic<std::uint64_t> nodes_restored_{0};
    std::atomic<std::uint64_t> cross_thread_violations_{0};
};

// Default semantic zone-to-token bindings shared by flagship themes.
[[nodiscard]] std::vector<ZoneBinding> default_zone_bindings();

} // namespace betteram::core
