#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace betteram::core {

enum class PluginHealthState : std::uint8_t {
    Healthy = 0,
    Throttled = 1,
    Quarantined = 2,
};

struct PluginBudget {
    double max_tick_ms{8.0};
    double max_shader_frame_ms{4.0};
    std::uint64_t max_memory_bytes{24ULL * 1024ULL * 1024ULL};
    std::uint32_t quarantine_strikes{3};
};

struct PluginTelemetrySample {
    double tick_ms{0.0};
    double shader_frame_ms{0.0};
    std::uint64_t memory_bytes{0};
};

struct PluginProfileRecord {
    std::string plugin_id;
    PluginHealthState state{PluginHealthState::Healthy};
    std::uint32_t budget_violations{0};
    double peak_tick_ms{0.0};
    double peak_shader_ms{0.0};
    std::uint64_t peak_memory_bytes{0};
    std::string last_diagnostic;
};

class PluginProfiler {
public:
    explicit PluginProfiler(PluginBudget budget = {}) : budget_(budget) {}

    PluginProfileRecord record_sample(const std::string& plugin_id, const PluginTelemetrySample& sample);
    [[nodiscard]] PluginProfileRecord inspect(const std::string& plugin_id) const;
    [[nodiscard]] std::vector<PluginProfileRecord> snapshot_all() const;
    void clear_quarantine(const std::string& plugin_id);

private:
    PluginBudget budget_{};
    std::unordered_map<std::string, PluginProfileRecord> records_;
};

} // namespace betteram::core
