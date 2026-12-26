#include "betteram/core/ui_bridge.hpp"

#include <algorithm>
#include <unordered_set>

namespace betteram::core {

VirtualSlice compute_virtual_slice(const VirtualWindowSpec& spec) noexcept {
    if (spec.total_items == 0 || spec.visible_count == 0) {
        return VirtualSlice{0, 0};
    }
    const std::size_t clamped_first = std::min(spec.first_visible, spec.total_items - 1);
    const std::size_t start = (clamped_first > spec.overscan) ? (clamped_first - spec.overscan) : 0;
    const std::size_t raw_end = clamped_first + spec.visible_count + spec.overscan;
    const std::size_t end = std::min(spec.total_items, raw_end);
    return VirtualSlice{start, end};
}

std::vector<UiPatchOp> diff_ui_trees(
    const std::vector<UiNode>& previous,
    const std::vector<UiNode>& next) {
    std::vector<UiPatchOp> ops;

    std::unordered_map<std::string_view, const UiNode*> prev_map;
    prev_map.reserve(previous.size());
    for (const auto& n : previous) prev_map.emplace(n.key, &n);

    std::unordered_set<std::string_view> next_keys;
    next_keys.reserve(next.size());
    for (const auto& n : next) next_keys.insert(n.key);

    // Emit removals for disappeared keys.
    for (std::size_t i = 0; i < previous.size(); ++i) {
        if (!next_keys.contains(previous[i].key)) {
            ops.push_back(UiPatchOp{
                .kind = UiPatchKind::Remove,
                .key = previous[i].key,
                .index = i,
                .node = {},
            });
        }
    }

    // Emit inserts or minimal updates.
    for (std::size_t i = 0; i < next.size(); ++i) {
        const auto& n = next[i];
        const auto it = prev_map.find(n.key);
        if (it == prev_map.end()) {
            ops.push_back(UiPatchOp{
                .kind = UiPatchKind::Insert,
                .key = n.key,
                .index = i,
                .node = n,
            });
        } else {
            const UiNode* old = it->second;
            if (old->kind != n.kind || old->text != n.text || old->props != n.props) {
                ops.push_back(UiPatchOp{
                    .kind = UiPatchKind::Update,
                    .key = n.key,
                    .index = i,
                    .node = n,
                });
            }
        }
    }

    return ops;
}

} // namespace betteram::core
