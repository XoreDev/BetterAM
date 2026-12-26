#include "betteram/core/plugin_profiler.hpp"

#include <algorithm>

namespace betteram::core {

PluginProfileRecord PluginProfiler::record_sample(
    const std::string& plugin_id,
    const PluginTelemetrySample& sample) {
    auto& rec = records_[plugin_id];
    if (rec.plugin_id.empty()) rec.plugin_id = plugin_id;

    rec.peak_tick_ms = std::max(rec.peak_tick_ms, sample.tick_ms);
    rec.peak_shader_ms = std::max(rec.peak_shader_ms, sample.shader_frame_ms);
    rec.peak_memory_bytes = std::max(rec.peak_memory_bytes, sample.memory_bytes);

    std::string reason;
    if (sample.tick_ms > budget_.max_tick_ms) {
        reason = "JS tick exceeded " + std::to_string(budget_.max_tick_ms) + " ms budget";
    } else if (sample.shader_frame_ms > budget_.max_shader_frame_ms) {
        reason = "Shader frame exceeded " + std::to_string(budget_.max_shader_frame_ms) + " ms budget";
    } else if (sample.memory_bytes > budget_.max_memory_bytes) {
        reason = "Memory usage exceeded sandbox cap";
    }

    if (!reason.empty()) {
        rec.budget_violations += 1;
        rec.last_diagnostic = reason;
        if (rec.budget_violations >= budget_.quarantine_strikes) {
            rec.state = PluginHealthState::Quarantined;
        } else {
            rec.state = PluginHealthState::Throttled;
        }
    }
    return rec;
}

PluginProfileRecord PluginProfiler::inspect(const std::string& plugin_id) const {
    const auto it = records_.find(plugin_id);
    if (it == records_.end()) {
        return PluginProfileRecord{.plugin_id = plugin_id};
    }
    return it->second;
}

std::vector<PluginProfileRecord> PluginProfiler::snapshot_all() const {
    std::vector<PluginProfileRecord> out;
    out.reserve(records_.size());
    for (const auto& [_, rec] : records_) out.push_back(rec);
    std::sort(out.begin(), out.end(), [](const PluginProfileRecord& a, const PluginProfileRecord& b) {
        return a.plugin_id < b.plugin_id;
    });
    return out;
}

void PluginProfiler::clear_quarantine(const std::string& plugin_id) {
    auto it = records_.find(plugin_id);
    if (it != records_.end()) {
        it->second.state = PluginHealthState::Healthy;
        it->second.budget_violations = 0;
        it->second.last_diagnostic.clear();
    }
}

} // namespace betteram::core
