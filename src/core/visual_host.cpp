#include "betteram/core/visual_host.hpp"

#include <algorithm>
#include <utility>

namespace betteram::core {

namespace {

[[nodiscard]] bool is_window_seen(const PresenceInput& w) noexcept {
    return w.window_visible && !w.window_minimized && !w.window_occluded && w.on_current_desktop;
}

[[nodiscard]] bool eval_any_seen(const std::unordered_map<WindowKind, PresenceInput>& windows) noexcept {
    for (const auto& [_, w] : windows) {
        if (is_window_seen(w)) return true;
    }
    return false;
}

} // namespace

void PresenceController::update_window(WindowKind kind, const PresenceInput& state) {
    bool changed = false;
    {
        std::scoped_lock lk(mu_);
        const bool prev_seen = eval_any_seen(windows_);
        windows_[kind] = state;
        const bool next_seen = eval_any_seen(windows_);
        changed = (prev_seen != next_seen);
    }
    if (changed) {
        transitions_.fetch_add(1, std::memory_order_release);
    }
}

void PresenceController::remove_window(WindowKind kind) {
    bool changed = false;
    {
        std::scoped_lock lk(mu_);
        const bool prev_seen = eval_any_seen(windows_);
        windows_.erase(kind);
        const bool next_seen = eval_any_seen(windows_);
        changed = (prev_seen != next_seen);
    }
    if (changed) {
        transitions_.fetch_add(1, std::memory_order_release);
    }
}

void PresenceController::set_global_flags(bool playback_active, bool reduced_motion, bool battery_saver) {
    bool changed = false;
    {
        std::scoped_lock lk(mu_);
        const bool prev = eval_any_seen(windows_) && playback_active_ && !reduced_motion_ && !battery_saver_;
        playback_active_ = playback_active;
        reduced_motion_ = reduced_motion;
        battery_saver_ = battery_saver;
        const bool next = eval_any_seen(windows_) && playback_active_ && !reduced_motion_ && !battery_saver_;
        changed = (prev != next);
    }
    if (changed) {
        transitions_.fetch_add(1, std::memory_order_release);
    }
}

bool PresenceController::any_window_seen() const noexcept {
    std::scoped_lock lk(mu_);
    return eval_any_seen(windows_);
}

bool PresenceController::should_animate_gpu() const noexcept {
    std::scoped_lock lk(mu_);
    return eval_any_seen(windows_) && playback_active_ && !reduced_motion_ && !battery_saver_;
}

bool PresenceController::should_tick_ui() const noexcept {
    std::scoped_lock lk(mu_);
    return eval_any_seen(windows_);
}

WindowVisualHost::WindowVisualHost(WindowKind kind, std::shared_ptr<IXamlSurfaceAdapter> adapter)
    : kind_(kind), adapter_(std::move(adapter)) {}

WindowVisualHost::~WindowVisualHost() = default;

void WindowVisualHost::set_bindings(std::vector<ZoneBinding> bindings) {
    std::scoped_lock lk(config_mu_);
    bindings_ = std::move(bindings);
}

bool WindowVisualHost::check_ui_thread() noexcept {
    if (!adapter_) return false;
    if (std::this_thread::get_id() != adapter_->owner_thread_id()) {
        cross_thread_violations_.fetch_add(1, std::memory_order_release);
        return false;
    }
    return true;
}

bool WindowVisualHost::on_node_mounted(LiveNodeHandle node) {
    if (!check_ui_thread()) return false;
    live_nodes_[node.node_id] = std::move(node.zone_id);
    dirty_nodes_.insert(node.node_id);
    return true;
}

bool WindowVisualHost::on_node_unmounted(std::uint64_t node_id) {
    if (!check_ui_thread()) return false;
    live_nodes_.erase(node_id);
    dirty_nodes_.erase(node_id);
    // Drop stale applied records for destroyed XAML nodes so we never touch dead handles on restore.
    for (auto it = applied_records_.begin(); it != applied_records_.end();) {
        if (it->first.node_id == node_id) {
            it = applied_records_.erase(it);
        } else {
            ++it;
        }
    }
    std::erase_if(restore_order_, [node_id](const PropertySlotKey& k) { return k.node_id == node_id; });
    return true;
}

void WindowVisualHost::publish_snapshot(std::shared_ptr<const CompiledThemeSnapshot> snapshot) {
    std::scoped_lock lk(config_mu_);
    pending_snapshot_ = std::move(snapshot);
    pending_clear_ = (pending_snapshot_ == nullptr);
}

bool WindowVisualHost::flush_on_ui_thread() {
    if (!check_ui_thread()) return false;

    std::shared_ptr<const CompiledThemeSnapshot> snap;
    std::vector<ZoneBinding> bindings;
    bool clear_requested = false;
    {
        std::scoped_lock lk(config_mu_);
        snap = pending_snapshot_;
        bindings = bindings_;
        clear_requested = pending_clear_;
    }

    if (clear_requested) {
        return clear_and_restore_on_ui_thread();
    }
    if (!snap) {
        return true;
    }

    const bool full_snapshot_changed = (snap->revision != applied_revision_.load(std::memory_order_acquire));

    // Build fast zone -> list of bindings index for this flush pass.
    std::unordered_map<std::string_view, std::vector<const ZoneBinding*>> by_zone;
    by_zone.reserve(bindings.size());
    for (const auto& b : bindings) {
        by_zone[b.zone_id].push_back(&b);
    }

    auto apply_node = [&](std::uint64_t node_id, const std::string& zone_id) {
        const auto zit = by_zone.find(zone_id);
        if (zit == by_zone.end()) return;

        for (const ZoneBinding* binding : zit->second) {
            const auto tok = snap->find(binding->token_key);
            if (!tok) continue;

            const PropertySlotKey slot{node_id, binding->property_key};
            auto rec_it = applied_records_.find(slot);
            if (rec_it != applied_records_.end()) {
                // Skip identical brush color writes (zero-flicker incremental diff).
                if (rec_it->second.last_written_color == tok->rgba) {
                    writes_skipped_.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                if (adapter_->write_brush_color(node_id, binding->property_key, tok->rgba)) {
                    rec_it->second.last_written_color = tok->rgba;
                    writes_performed_.fetch_add(1, std::memory_order_relaxed);
                }
            } else {
                const auto orig = adapter_->read_brush_color(node_id, binding->property_key);
                if (!orig) continue;
                if (adapter_->write_brush_color(node_id, binding->property_key, tok->rgba)) {
                    applied_records_.emplace(slot, PropertyRecord{*orig, tok->rgba});
                    restore_order_.push_back(slot);
                    writes_performed_.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
    };

    if (full_snapshot_changed) {
        for (const auto& [node_id, zone_id] : live_nodes_) {
            apply_node(node_id, zone_id);
        }
        applied_revision_.store(snap->revision, std::memory_order_release);
    } else {
        for (const std::uint64_t node_id : dirty_nodes_) {
            const auto it = live_nodes_.find(node_id);
            if (it != live_nodes_.end()) {
                apply_node(node_id, it->second);
            }
        }
    }

    dirty_nodes_.clear();
    return true;
}

bool WindowVisualHost::clear_and_restore_on_ui_thread() {
    if (!check_ui_thread()) return false;

    // Restore strictly in reverse application order.
    for (auto it = restore_order_.rbegin(); it != restore_order_.rend(); ++it) {
        const auto rec_it = applied_records_.find(*it);
        if (rec_it != applied_records_.end() && live_nodes_.contains(it->node_id)) {
            if (adapter_->restore_brush_color(it->node_id, it->property_key, rec_it->second.original_color)) {
                nodes_restored_.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    applied_records_.clear();
    restore_order_.clear();
    dirty_nodes_.clear();
    applied_revision_.store(0, std::memory_order_release);

    {
        std::scoped_lock lk(config_mu_);
        pending_clear_ = false;
    }
    return true;
}

VisualApplyStats WindowVisualHost::stats() const noexcept {
    return VisualApplyStats{
        .writes_performed = writes_performed_.load(std::memory_order_relaxed),
        .writes_skipped_unchanged = writes_skipped_.load(std::memory_order_relaxed),
        .nodes_restored = nodes_restored_.load(std::memory_order_relaxed),
        .cross_thread_violations = cross_thread_violations_.load(std::memory_order_relaxed),
    };
}

std::vector<ZoneBinding> default_zone_bindings() {
    return {
        {"shell.window", "Background", "canvas"},
        {"shell.sidebar", "Background", "surface"},
        {"shell.sidebar", "BorderBrush", "hairline"},
        {"shell.content", "Background", "canvas"},
        {"playbar.surface", "Background", "surface"},
        {"playbar.surface", "BorderBrush", "hairline"},
        {"playbar.title", "Foreground", "ink.on_surface"},
        {"playbar.artist", "Foreground", "ink.subtitle_on_surface"},
        {"playbar.accent", "Background", "accent.ink"},
        {"page.title", "Foreground", "ink.primary"},
        {"page.subtitle", "Foreground", "ink.secondary"},
        {"mini.surface", "Background", "surface"},
        {"mini.title", "Foreground", "ink.on_surface"},
        {"mini.artist", "Foreground", "ink.subtitle_on_surface"},
    };
}

} // namespace betteram::core
