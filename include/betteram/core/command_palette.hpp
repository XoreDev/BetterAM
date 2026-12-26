#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace betteram::core {

struct PaletteCommand {
    std::string id;
    std::string title;
    std::string category; // "Theme", "Audio DSP", "AutoMix", "Navigation", "Sleep Timer"
    std::string shortcut;
    std::uint32_t recent_rank{0};
};

struct RankedCommand {
    const PaletteCommand* command{nullptr};
    int score{0};
};

class CommandPaletteIndex {
public:
    void set_commands(std::vector<PaletteCommand> commands);
    [[nodiscard]] std::vector<RankedCommand> search(std::string_view query, std::size_t max_results = 12) const;

private:
    std::vector<PaletteCommand> commands_;
};

} // namespace betteram::core
