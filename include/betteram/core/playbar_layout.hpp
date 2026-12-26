#pragma once

#include <cstdint>

namespace betteram::core {

enum class PlaybarStyle : std::uint8_t {
    DockedBottom = 0, // Atelier / Mica Native
    FloatingDock = 1, // Prism / Kino
    HardwareRack = 2, // Rack 01 (includes recessed telemetry OLED strip)
};

struct PlaybarViewport {
    double window_width_px{1440.0};
    double dpi_scale{1.0}; // 1.0, 1.25, 1.5, 2.0
    double sidebar_width_dip{240.0};
    bool sidebar_collapsed{false};
    PlaybarStyle style{PlaybarStyle::FloatingDock};
    bool show_telemetry_meter{false};
};

struct PlaybarLayoutResult {
    double logical_window_width_dip{0.0};
    double bar_width_dip{0.0};
    double bar_height_dip{0.0};
    double horizontal_margin_dip{0.0};
    double bottom_margin_dip{0.0};

    // Exact non-overlapping horizontal slot widths in DIPs:
    double artwork_size_dip{0.0};
    double metadata_width_dip{0.0};
    double transport_width_dip{0.0};
    double meter_width_dip{0.0};
    double utility_width_dip{0.0};
    double flexible_gap_dip{0.0};

    // Guaranteed clearance reserved under scrollable content pages so bottom album titles never clip.
    double content_bottom_clearance_dip{0.0};

    // Ratio of unused empty void to total bar width (must stay tightly bounded).
    double dead_void_ratio{0.0};
    bool valid{false};
};

[[nodiscard]] PlaybarLayoutResult solve_playbar_layout(const PlaybarViewport& vp) noexcept;

} // namespace betteram::core
