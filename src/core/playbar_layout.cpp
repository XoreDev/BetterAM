#include "betteram/core/playbar_layout.hpp"

#include <algorithm>

namespace betteram::core {

PlaybarLayoutResult solve_playbar_layout(const PlaybarViewport& vp) noexcept {
    PlaybarLayoutResult r{};
    if (vp.window_width_px <= 0.0 || vp.dpi_scale <= 0.0) {
        return r;
    }

    const double dip_w = vp.window_width_px / vp.dpi_scale;
    r.logical_window_width_dip = dip_w;

    // Bar outer geometry by theme archetype
    switch (vp.style) {
        case PlaybarStyle::DockedBottom:
            r.horizontal_margin_dip = 0.0;
            r.bottom_margin_dip = 0.0;
            r.bar_height_dip = 76.0;
            r.artwork_size_dip = 52.0;
            break;
        case PlaybarStyle::FloatingDock:
            r.horizontal_margin_dip = (dip_w >= 1100.0) ? 16.0 : 10.0;
            r.bottom_margin_dip = 12.0;
            r.bar_height_dip = 74.0;
            r.artwork_size_dip = 50.0;
            break;
        case PlaybarStyle::HardwareRack:
            r.horizontal_margin_dip = 8.0;
            r.bottom_margin_dip = 8.0;
            r.bar_height_dip = 84.0;
            r.artwork_size_dip = 58.0;
            break;
    }

    const double max_bar_w = std::max(320.0, dip_w - 2.0 * r.horizontal_margin_dip);
    // Keep floating dock optically anchored on ultrawides so controls never drift 3000px apart.
    const double cap_w = (vp.style == PlaybarStyle::FloatingDock) ? 1480.0 : max_bar_w;
    r.bar_width_dip = std::min(max_bar_w, cap_w);

    const double inner_padding = 32.0; // 16 left + 16 right
    const double usable = std::max(280.0, r.bar_width_dip - inner_padding);

    // Fixed ergonomic transport cluster (Shuffle, Prev, Play, Next, Repeat)
    r.transport_width_dip = (usable >= 680.0) ? 216.0 : 164.0;

    // Utility cluster (Signal-Path X-Ray badge, Volume, Queue, Lyrics, FullScreen)
    r.utility_width_dip = (usable >= 860.0) ? 240.0 : (usable >= 640.0 ? 184.0 : 120.0);

    // Recessed telemetry meter (only shown when requested AND enough width exists without crushing metadata)
    const bool fit_meter = vp.show_telemetry_meter && usable >= 780.0;
    r.meter_width_dip = fit_meter ? 108.0 : 0.0;

    // Give metadata (cover + title + artist + scrubber) generous priority so artist names never hard-clip.
    const double non_meta = r.artwork_size_dip + 12.0 + r.transport_width_dip + r.meter_width_dip + r.utility_width_dip;
    const double remaining = std::max(0.0, usable - non_meta);

    // Allocate 88% of remaining horizontal space to metadata + scrubber track, leaving at most 12% optical breathing gaps.
    const double min_meta = std::min(160.0, remaining);
    r.metadata_width_dip = std::max(min_meta, remaining * 0.88);
    r.flexible_gap_dip = std::max(0.0, remaining - r.metadata_width_dip);

    const double occupied = r.artwork_size_dip + 12.0 + r.metadata_width_dip +
                            r.transport_width_dip + r.meter_width_dip + r.utility_width_dip;
    r.dead_void_ratio = std::clamp((usable - occupied) / usable, 0.0, 1.0);

    // Reserve exact bottom clearance + 12 dip breathing room so the last album shelf row NEVER clips!
    r.content_bottom_clearance_dip = r.bar_height_dip + r.bottom_margin_dip + 12.0;

    r.valid = (r.bar_width_dip > 0.0) &&
              (occupied <= usable + 1e-6) &&
              (r.metadata_width_dip >= 120.0 || dip_w < 640.0) &&
              (r.dead_void_ratio <= 0.15);
    return r;
}

} // namespace betteram::core
