#include "betteram/core/command_palette.hpp"

#include <algorithm>
#include <cctype>

namespace betteram::core {

namespace {

char lower_ch(char c) noexcept {
    return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
}

// Fast subsequence fuzzy scorer favoring contiguous runs, prefix matches, and word boundaries.
int fuzzy_score(std::string_view query, std::string_view target) noexcept {
    if (query.empty()) return 1;
    std::size_t qi = 0;
    int score = 0;
    int consecutive = 0;

    for (std::size_t ti = 0; ti < target.size() && qi < query.size(); ++ti) {
        if (lower_ch(target[ti]) == lower_ch(query[qi])) {
            ++qi;
            ++consecutive;
            score += 10 + consecutive * 6;
            if (ti == 0) {
                score += 24;
            } else if (target[ti - 1] == ' ' || target[ti - 1] == '-' || target[ti - 1] == ':') {
                score += 18;
            }
        } else {
            consecutive = 0;
        }
    }

    if (qi < query.size()) return -1;
    // Slight preference for tighter target strings.
    score -= static_cast<int>(target.size() / 4);
    return score;
}

} // namespace

void CommandPaletteIndex::set_commands(std::vector<PaletteCommand> commands) {
    commands_ = std::move(commands);
}

std::vector<RankedCommand> CommandPaletteIndex::search(std::string_view query, std::size_t max_results) const {
    std::vector<RankedCommand> results;
    results.reserve(commands_.size());

    for (const auto& cmd : commands_) {
        const int title_score = fuzzy_score(query, cmd.title);
        const int cat_score = fuzzy_score(query, cmd.category);
        int best = std::max(title_score, cat_score > 0 ? cat_score - 12 : -1);
        if (best < 0) continue;
        best += static_cast<int>(std::min<std::uint32_t>(cmd.recent_rank, 10) * 3);
        results.push_back(RankedCommand{&cmd, best});
    }

    std::stable_sort(results.begin(), results.end(), [](const RankedCommand& a, const RankedCommand& b) {
        if (a.score != b.score) return a.score > b.score;
        return a.command->title < b.command->title;
    });

    if (results.size() > max_results) {
        results.resize(max_results);
    }
    return results;
}

} // namespace betteram::core
