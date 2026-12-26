#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace betteram::core {

// Retained-mode UI node supporting unlimited UTF-8 payloads (no 500-byte chunking or 300-node cap).
struct UiNode {
    std::string key;
    std::string kind; // "stack", "row", "card", "richtext", "virtual-grid", "diff-curtain", "meter"
    std::unordered_map<std::string, std::string> props;
    std::string text; // Arbitrary UTF-8 length
};

enum class UiPatchKind : std::uint8_t {
    Insert = 0,
    Update = 1,
    Remove = 2,
};

struct UiPatchOp {
    UiPatchKind kind{UiPatchKind::Update};
    std::string key;
    std::size_t index{0};
    UiNode node{};
};

struct VirtualWindowSpec {
    std::size_t total_items{0};
    std::size_t first_visible{0};
    std::size_t visible_count{16};
    std::size_t overscan{4};
};

struct VirtualSlice {
    std::size_t start_index{0};
    std::size_t end_index_exclusive{0}; // Only [start_index, end_index_exclusive) materialize as WinUI controls
};

[[nodiscard]] VirtualSlice compute_virtual_slice(const VirtualWindowSpec& spec) noexcept;

// Computes minimal keyed diff between previous and next virtualized UI node lists.
[[nodiscard]] std::vector<UiPatchOp> diff_ui_trees(
    const std::vector<UiNode>& previous,
    const std::vector<UiNode>& next);

} // namespace betteram::core
