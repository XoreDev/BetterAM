#include "betteram/core/smart_dj_planner.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <locale>
#include <numbers>
#include <numeric>
#include <sstream>

namespace betteram::core {

namespace {

using json = nlohmann::json;

// Pitch class (0=C, 1=C#/Db, ..., 11=B) -> Camelot wheel number.
// Major (B): C=8B, C#=3B, D=10B, Eb=5B, E=12B, F=7B, F#=2B, G=9B, Ab=4B, A=11B, Bb=6B, B=1B
constexpr std::array<int, 12> kMajorToCamelot = {8, 3, 10, 5, 12, 7, 2, 9, 4, 11, 6, 1};
// Minor (A): Cm=5A, C#m=12A, Dm=7A, Ebm=2A, Em=9A, Fm=4A, F#m=11A, Gm=6A, Abm=1A, Am=8A, Bbm=3A, Bm=10A
constexpr std::array<int, 12> kMinorToCamelot = {5, 12, 7, 2, 9, 4, 11, 6, 1, 8, 3, 10};

constexpr double kCurveFitWeight = 0.22;

bool is_ascii_space(char ch) noexcept {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\v' || ch == '\f';
}

char to_lower_char(char ch) noexcept {
    if (ch >= 'A' && ch <= 'Z') {
        return static_cast<char>(ch - 'A' + 'a');
    }
    return ch;
}

std::string_view trim_view(std::string_view sv) noexcept {
    while (!sv.empty() && is_ascii_space(sv.front())) {
        sv.remove_prefix(1u);
    }
    while (!sv.empty() && is_ascii_space(sv.back())) {
        sv.remove_suffix(1u);
    }
    return sv;
}

bool iequals_ascii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (to_lower_char(a[i]) != to_lower_char(b[i])) {
            return false;
        }
    }
    return true;
}

bool istarts_with_word(std::string_view text, std::string_view word) noexcept {
    if (text.size() < word.size()) {
        return false;
    }
    for (std::size_t i = 0; i < word.size(); ++i) {
        if (to_lower_char(text[i]) != to_lower_char(word[i])) {
            return false;
        }
    }
    if (text.size() == word.size()) {
        return true;
    }
    const char next = text[word.size()];
    return is_ascii_space(next) || next == '-' || next == '_';
}

std::string normalize_key_part(std::string_view input) {
    const std::string_view trimmed = trim_view(input);
    std::string out;
    out.reserve(trimmed.size());
    bool prev_space = false;
    for (char ch : trimmed) {
        if (is_ascii_space(ch)) {
            if (!prev_space) {
                out.push_back(' ');
                prev_space = true;
            }
        } else {
            out.push_back(to_lower_char(ch));
            prev_space = false;
        }
    }
    return out;
}

std::string sanitize_single_line(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (char ch : input) {
        if (ch == '\r' || ch == '\n') {
            out.push_back(' ');
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

std::string csv_escape(std::string_view field) {
    bool needs_quotes = false;
    for (char ch : field) {
        if (ch == ',' || ch == '"' || ch == '\r' || ch == '\n') {
            needs_quotes = true;
            break;
        }
    }
    if (!needs_quotes) {
        return std::string(field);
    }
    std::string out;
    out.reserve(field.size() + 4u);
    out.push_back('"');
    for (char ch : field) {
        if (ch == '"') {
            out.push_back('"');
        }
        out.push_back(ch);
    }
    out.push_back('"');
    return out;
}

std::string format_fixed(double value, int precision) {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << std::fixed << std::setprecision(precision) << value;
    return oss.str();
}

std::filesystem::path default_betteram_home_dir() {
    std::filesystem::path base;
#ifdef _WIN32
    char* raw = nullptr;
    std::size_t len = 0;
    if (_dupenv_s(&raw, &len, "USERPROFILE") == 0 && raw != nullptr) {
        if (raw[0] != '\0') {
            base = std::filesystem::path(raw);
        }
        std::free(raw);
    }
#else
    if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
        base = std::filesystem::path(home);
    }
#endif
    if (base.empty()) {
        std::error_code ec;
        base = std::filesystem::temp_directory_path(ec);
    }
    return base / ".betteram";
}

double target_energy_at(std::size_t pos, std::size_t count, DjSetCurve curve) noexcept {
    const double u = (count <= 1u)
                         ? 0.5
                         : static_cast<double>(pos) / static_cast<double>(count - 1u);
    switch (curve) {
        case DjSetCurve::WarmUpBuild:
            return 0.25 + 0.65 * u;
        case DjSetCurve::PeakTimeClub:
            return 0.65 + 0.30 * std::sin(std::numbers::pi_v<double> * std::pow(u, 0.85));
        case DjSetCurve::ChillWindDown:
            return 0.80 - 0.60 * u;
    }
    return 0.5;
}

double evaluate_window_objective(
    const std::vector<AnalyzedTrackEntry>& pool,
    const std::vector<std::size_t>& order,
    const std::vector<double>& target_energy,
    std::size_t lo,
    std::size_t hi) noexcept {
    double score = 0.0;
    for (std::size_t p = lo; p <= hi; ++p) {
        const double e = std::clamp(pool[order[p]].energy, 0.0, 1.0);
        score += kCurveFitWeight * (1.0 - std::abs(e - target_energy[p]));
        if (p < hi) {
            const double target_delta = target_energy[p + 1u] - target_energy[p];
            score += dj_transition_score(pool[order[p]], pool[order[p + 1u]], target_delta);
        }
    }
    return score;
}

double evaluate_full_objective(
    const std::vector<AnalyzedTrackEntry>& pool,
    const std::vector<std::size_t>& order,
    const std::vector<double>& target_energy) noexcept {
    if (order.empty()) {
        return 0.0;
    }
    return evaluate_window_objective(pool, order, target_energy, 0u, order.size() - 1u);
}

std::vector<std::size_t> build_greedy_order(
    const std::vector<AnalyzedTrackEntry>& pool,
    const std::vector<double>& target_energy,
    std::size_t start_idx) {
    const std::size_t n = pool.size();
    std::vector<std::size_t> order;
    order.reserve(n);
    std::vector<bool> used(n, false);

    order.push_back(start_idx);
    used[start_idx] = true;

    for (std::size_t pos = 1u; pos < n; ++pos) {
        const std::size_t prev_idx = order.back();
        const double target_delta = target_energy[pos] - target_energy[pos - 1u];
        std::size_t best_idx = n;
        double best_score = -1e9;

        for (std::size_t cand = 0u; cand < n; ++cand) {
            if (used[cand]) {
                continue;
            }
            const double e = std::clamp(pool[cand].energy, 0.0, 1.0);
            const double curve_fit = 1.0 - std::abs(e - target_energy[pos]);
            const double s = dj_transition_score(pool[prev_idx], pool[cand], target_delta) +
                             kCurveFitWeight * curve_fit;
            if (s > best_score) {
                best_score = s;
                best_idx = cand;
            }
        }

        if (best_idx < n) {
            order.push_back(best_idx);
            used[best_idx] = true;
        }
    }
    return order;
}

void refine_order_2opt(
    const std::vector<AnalyzedTrackEntry>& pool,
    std::vector<std::size_t>& order,
    const std::vector<double>& target_energy,
    bool seed_locked) {
    const std::size_t n = order.size();
    if (n < 3u) {
        return;
    }
    const std::size_t i_start = seed_locked ? 1u : 0u;
    constexpr int kMaxPasses = 30;
    constexpr double kEps = 1e-9;

    for (int pass = 0; pass < kMaxPasses; ++pass) {
        bool improved = false;

        // 2-opt segment reversal refinement.
        for (std::size_t i = i_start; i + 1u < n; ++i) {
            for (std::size_t k = i + 1u; k < n; ++k) {
                const std::size_t lo = (i > 0u) ? (i - 1u) : 0u;
                const std::size_t hi = (k + 1u < n) ? (k + 1u) : (n - 1u);
                const double before = evaluate_window_objective(pool, order, target_energy, lo, hi);

                std::reverse(
                    order.begin() + static_cast<std::ptrdiff_t>(i),
                    order.begin() + static_cast<std::ptrdiff_t>(k + 1u));

                const double after = evaluate_window_objective(pool, order, target_energy, lo, hi);
                if (after > before + kEps) {
                    improved = true;
                } else {
                    std::reverse(
                        order.begin() + static_cast<std::ptrdiff_t>(i),
                        order.begin() + static_cast<std::ptrdiff_t>(k + 1u));
                }
            }
        }

        // Single-track relocation (Or-opt-1) for moderate set sizes to further tighten energy curves.
        if (n <= 64u) {
            for (std::size_t src = i_start; src < n; ++src) {
                for (std::size_t dst = i_start; dst < n; ++dst) {
                    if (src == dst) {
                        continue;
                    }
                    const std::size_t min_pos = std::min(src, dst);
                    const std::size_t max_pos = std::max(src, dst);
                    const std::size_t lo = (min_pos > 0u) ? (min_pos - 1u) : 0u;
                    const std::size_t hi = (max_pos + 1u < n) ? (max_pos + 1u) : (n - 1u);
                    const double before = evaluate_window_objective(pool, order, target_energy, lo, hi);

                    const std::size_t moved = order[src];
                    if (src < dst) {
                        for (std::size_t p = src; p < dst; ++p) {
                            order[p] = order[p + 1u];
                        }
                        order[dst] = moved;
                    } else {
                        for (std::size_t p = src; p > dst; --p) {
                            order[p] = order[p - 1u];
                        }
                        order[dst] = moved;
                    }

                    const double after = evaluate_window_objective(pool, order, target_energy, lo, hi);
                    if (after > before + kEps) {
                        improved = true;
                    } else {
                        // Revert move.
                        if (src < dst) {
                            for (std::size_t p = dst; p > src; --p) {
                                order[p] = order[p - 1u];
                            }
                            order[src] = moved;
                        } else {
                            for (std::size_t p = dst; p < src; ++p) {
                                order[p] = order[p + 1u];
                            }
                            order[src] = moved;
                        }
                    }
                }
            }
        }

        if (!improved) {
            break;
        }
    }
}

bool is_same_track(const AnalyzedTrackEntry& a, const AnalyzedTrackEntry& b) {
    if (!a.track_id.empty() && !b.track_id.empty()) {
        return a.track_id == b.track_id;
    }
    return TrackMemoryStore::make_track_key(a.title, a.artist) ==
           TrackMemoryStore::make_track_key(b.title, b.artist);
}

std::string json_get_string(const json& obj, const char* key, std::string_view fallback = {}) {
    const auto it = obj.find(key);
    if (it != obj.end() && it->is_string()) {
        return it->get<std::string>();
    }
    return std::string(fallback);
}

double json_get_double(const json& obj, const char* key, double fallback = 0.0) {
    const auto it = obj.find(key);
    if (it != obj.end() && it->is_number()) {
        return it->get<double>();
    }
    return fallback;
}

float json_get_float(const json& obj, const char* key, float fallback = 0.0f) {
    const auto it = obj.find(key);
    if (it != obj.end() && it->is_number()) {
        return static_cast<float>(it->get<double>());
    }
    return fallback;
}

bool json_get_bool(const json& obj, const char* key, bool fallback = false) {
    const auto it = obj.find(key);
    if (it != obj.end() && it->is_boolean()) {
        return it->get<bool>();
    }
    return fallback;
}

bool read_file_to_string(const std::filesystem::path& path, std::string& out, std::string* error_out) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        if (error_out != nullptr) {
            *error_out = "Unable to open file for reading: " + path.string();
        }
        return false;
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    if (ifs.bad()) {
        if (error_out != nullptr) {
            *error_out = "Failed while reading file: " + path.string();
        }
        return false;
    }
    out = oss.str();
    return true;
}

} // namespace

std::string CamelotCode::to_string() const {
    if (!valid()) {
        return {};
    }
    return std::to_string(number) + std::string(1, letter);
}

CamelotCode parse_camelot_key(std::string_view key_str) noexcept {
    std::string_view s = trim_view(key_str);
    if (s.empty()) {
        return {};
    }

    // 1) Direct Camelot code: "8A", "08a", "12B", "8A (Am)"
    if (s.front() >= '0' && s.front() <= '9') {
        int num = 0;
        std::size_t idx = 0;
        while (idx < s.size() && s[idx] >= '0' && s[idx] <= '9') {
            num = num * 10 + (s[idx] - '0');
            ++idx;
            if (idx > 2u) {
                return {};
            }
        }
        if (num < 1 || num > 12) {
            return {};
        }
        while (idx < s.size() && (is_ascii_space(s[idx]) || s[idx] == '-' || s[idx] == '_')) {
            ++idx;
        }
        if (idx >= s.size()) {
            return {};
        }
        const char ch = s[idx];
        char letter = 0;
        if (ch == 'A' || ch == 'a') {
            letter = 'A';
        } else if (ch == 'B' || ch == 'b') {
            letter = 'B';
        } else {
            return {};
        }
        ++idx;
        if (idx < s.size() && !is_ascii_space(s[idx]) && s[idx] != '(') {
            return {};
        }
        return CamelotCode{num, letter};
    }

    // 2) Musical key notation: "A minor", "C major", "F#m", "Db", "Bb min", "G♯m", "E♭"
    int pc = -1;
    switch (to_lower_char(s.front())) {
        case 'c': pc = 0; break;
        case 'd': pc = 2; break;
        case 'e': pc = 4; break;
        case 'f': pc = 5; break;
        case 'g': pc = 7; break;
        case 'a': pc = 9; break;
        case 'b': pc = 11; break;
        default: return {};
    }
    s.remove_prefix(1u);

    // Optional symbolic accidental immediately following root letter.
    if (!s.empty()) {
        if (s.front() == '#') {
            pc = (pc + 1) % 12;
            s.remove_prefix(1u);
        } else if (s.front() == 'b' || s.front() == 'B') {
            pc = (pc + 11) % 12;
            s.remove_prefix(1u);
        } else if (s.size() >= 3u &&
                   static_cast<unsigned char>(s[0]) == 0xE2u &&
                   static_cast<unsigned char>(s[1]) == 0x99u &&
                   static_cast<unsigned char>(s[2]) == 0xAFu) {
            // Unicode sharp U+266F
            pc = (pc + 1) % 12;
            s.remove_prefix(3u);
        } else if (s.size() >= 3u &&
                   static_cast<unsigned char>(s[0]) == 0xE2u &&
                   static_cast<unsigned char>(s[1]) == 0x99u &&
                   static_cast<unsigned char>(s[2]) == 0xADu) {
            // Unicode flat U+266D
            pc = (pc + 11) % 12;
            s.remove_prefix(3u);
        }
    }

    // Strip separators between root/accidental and optional word accidental or quality.
    auto strip_seps = [](std::string_view sv) noexcept {
        while (!sv.empty() && (is_ascii_space(sv.front()) || sv.front() == '_' ||
                               (sv.front() == '-' && sv.size() > 1u))) {
            sv.remove_prefix(1u);
        }
        return sv;
    };

    s = strip_seps(s);
    if (istarts_with_word(s, "sharp")) {
        pc = (pc + 1) % 12;
        s.remove_prefix(5u);
        s = strip_seps(s);
    } else if (istarts_with_word(s, "flat")) {
        pc = (pc + 11) % 12;
        s.remove_prefix(4u);
        s = strip_seps(s);
    }

    s = trim_view(s);
    bool is_minor = false;
    if (s.empty() || iequals_ascii(s, "maj") || iequals_ascii(s, "major")) {
        is_minor = false;
    } else if (iequals_ascii(s, "m") || iequals_ascii(s, "min") ||
               iequals_ascii(s, "minor") || s == "-") {
        is_minor = true;
    } else {
        return {};
    }

    const std::size_t idx = static_cast<std::size_t>(pc);
    return is_minor
               ? CamelotCode{kMinorToCamelot[idx], 'A'}
               : CamelotCode{kMajorToCamelot[idx], 'B'};
}

double camelot_compatibility_score(const CamelotCode& a, const CamelotCode& b) noexcept {
    if (!a.valid() || !b.valid()) {
        return 0.50;
    }

    const int diff_cw = (b.number - a.number + 12) % 12;
    const int dist = std::min(diff_cw, 12 - diff_cw);
    const bool same_letter = (a.letter == b.letter);

    if (dist == 0) {
        return same_letter ? 1.00 : 0.92;
    }
    if (dist == 1) {
        return same_letter ? 0.92 : 0.50;
    }
    if (same_letter) {
        if (diff_cw == 2 || diff_cw == 7) {
            return 0.78; // Classic +2 whole-step or +7 (+1 semitone) energy boost
        }
        if (diff_cw == 10) {
            return 0.68; // -2 step cooldown
        }
        if (diff_cw == 5) {
            return 0.60; // -7 (-1 semitone) step down
        }
        if (dist == 3) {
            return 0.35;
        }
        if (dist == 4) {
            return 0.28;
        }
        return 0.15; // dist == 6 (tritone clash)
    }

    // Opposite letter, dist >= 2
    if (dist == 3) {
        return 0.40; // Parallel-adjacent region
    }
    if (dist == 2) {
        return 0.38;
    }
    if (dist == 4) {
        return 0.25;
    }
    if (dist == 5) {
        return 0.20;
    }
    return 0.12;
}

double dj_transition_score(
    const AnalyzedTrackEntry& from,
    const AnalyzedTrackEntry& to,
    double target_energy_delta) noexcept {
    const CamelotCode c_from = parse_camelot_key(from.camelot_key);
    const CamelotCode c_to = parse_camelot_key(to.camelot_key);
    const double harmony_score = camelot_compatibility_score(c_from, c_to);

    double tempo_score = 0.60;
    if (from.bpm > 0.0 && to.bpm > 0.0) {
        const double denom = std::max(from.bpm, 1.0);
        const double diff_1x = std::abs(to.bpm - from.bpm) / denom;
        const double diff_2x = std::abs(to.bpm * 2.0 - from.bpm) / denom + 0.015;
        const double diff_half = std::abs(to.bpm * 0.5 - from.bpm) / denom + 0.015;
        const double eff_diff = std::min({diff_1x, diff_2x, diff_half});
        const double scaled = eff_diff / 0.115;
        tempo_score = std::exp(-(scaled * scaled));
    }

    const double from_energy = std::clamp(from.energy, 0.0, 1.0);
    const double to_energy = std::clamp(to.energy, 0.0, 1.0);
    const double actual_energy_delta = to_energy - from_energy;
    const double energy_err = std::abs(actual_energy_delta - target_energy_delta);
    const double energy_scaled = energy_err / 0.30;
    const double energy_score = std::exp(-(energy_scaled * energy_scaled));

    const double lufs_diff = std::abs(to.loudness_lufs - from.loudness_lufs);
    const double lufs_scaled = lufs_diff / 6.0;
    const double loudness_score = std::exp(-(lufs_scaled * lufs_scaled));

    const double combined =
        0.42 * harmony_score +
        0.35 * tempo_score +
        0.15 * energy_score +
        0.08 * loudness_score;
    return std::clamp(combined, 0.0, 1.0);
}

DjSetOrderResult build_optimal_dj_set(
    const std::vector<AnalyzedTrackEntry>& pool,
    DjSetCurve curve,
    std::string_view seed_track_id) {
    DjSetOrderResult result{};
    const std::size_t n = pool.size();
    if (n == 0u) {
        return result;
    }
    if (n == 1u) {
        result.ordered_tracks = pool;
        result.avg_compatibility_score = 1.0;
        result.avg_bpm_jump = 0.0;
        return result;
    }

    std::vector<double> target_energy(n, 0.5);
    for (std::size_t i = 0u; i < n; ++i) {
        target_energy[i] = target_energy_at(i, n, curve);
    }

    std::optional<std::size_t> seed_idx;
    if (!seed_track_id.empty()) {
        for (std::size_t i = 0u; i < n; ++i) {
            if (pool[i].track_id == seed_track_id) {
                seed_idx = i;
                break;
            }
        }
    }

    std::vector<std::size_t> candidate_starts;
    const bool seed_locked = seed_idx.has_value();
    if (seed_locked) {
        candidate_starts.push_back(*seed_idx);
    } else {
        candidate_starts.resize(n);
        std::iota(candidate_starts.begin(), candidate_starts.end(), std::size_t{0});
        std::stable_sort(
            candidate_starts.begin(),
            candidate_starts.end(),
            [&](std::size_t a, std::size_t b) {
                const double da = std::abs(std::clamp(pool[a].energy, 0.0, 1.0) - target_energy[0]);
                const double db = std::abs(std::clamp(pool[b].energy, 0.0, 1.0) - target_energy[0]);
                return da < db;
            });
        const std::size_t max_starts = std::min<std::size_t>(n, 8u);
        candidate_starts.resize(max_starts);
    }

    std::vector<std::size_t> best_order;
    double best_objective = -1e18;

    for (std::size_t start : candidate_starts) {
        std::vector<std::size_t> candidate = build_greedy_order(pool, target_energy, start);
        refine_order_2opt(pool, candidate, target_energy, seed_locked);
        const double obj = evaluate_full_objective(pool, candidate, target_energy);
        if (obj > best_objective) {
            best_objective = obj;
            best_order = std::move(candidate);
        }
    }

    result.ordered_tracks.reserve(n);
    for (std::size_t idx : best_order) {
        result.ordered_tracks.push_back(pool[idx]);
    }

    result.pair_scores.reserve(n - 1u);
    double score_sum = 0.0;
    double bpm_jump_sum = 0.0;
    std::size_t bpm_pairs = 0u;

    for (std::size_t i = 0u; i + 1u < n; ++i) {
        const double target_delta = target_energy[i + 1u] - target_energy[i];
        const double s = dj_transition_score(
            result.ordered_tracks[i],
            result.ordered_tracks[i + 1u],
            target_delta);
        result.pair_scores.push_back(s);
        score_sum += s;

        if (result.ordered_tracks[i].bpm > 0.0 && result.ordered_tracks[i + 1u].bpm > 0.0) {
            bpm_jump_sum += std::abs(result.ordered_tracks[i + 1u].bpm - result.ordered_tracks[i].bpm);
            ++bpm_pairs;
        }
    }

    result.avg_compatibility_score = score_sum / static_cast<double>(result.pair_scores.size());
    result.avg_bpm_jump = bpm_pairs > 0u ? (bpm_jump_sum / static_cast<double>(bpm_pairs)) : 0.0;
    return result;
}

std::vector<std::pair<AnalyzedTrackEntry, double>> find_best_next_tracks(
    const AnalyzedTrackEntry& current,
    const std::vector<AnalyzedTrackEntry>& pool,
    std::size_t limit) {
    std::vector<std::pair<AnalyzedTrackEntry, double>> ranked;
    if (limit == 0u || pool.empty()) {
        return ranked;
    }

    ranked.reserve(pool.size());
    for (const auto& candidate : pool) {
        if (is_same_track(current, candidate)) {
            continue;
        }
        const double score = dj_transition_score(current, candidate, 0.0);
        ranked.emplace_back(candidate, score);
    }

    std::stable_sort(
        ranked.begin(),
        ranked.end(),
        [](const auto& lhs, const auto& rhs) {
            if (std::abs(lhs.second - rhs.second) > 1e-12) {
                return lhs.second > rhs.second;
            }
            if (lhs.first.track_id != rhs.first.track_id) {
                return lhs.first.track_id < rhs.first.track_id;
            }
            return lhs.first.title < rhs.first.title;
        });

    if (ranked.size() > limit) {
        ranked.resize(limit);
    }
    return ranked;
}

std::string export_dj_set_m3u8(
    const std::vector<AnalyzedTrackEntry>& tracks,
    std::string_view set_title) {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << "#EXTM3U\n";
    if (!set_title.empty()) {
        oss << "#PLAYLIST:" << sanitize_single_line(set_title) << "\n";
    }

    for (const auto& t : tracks) {
        const long long dur = (t.duration_sec > 0.0)
                                  ? static_cast<long long>(std::llround(t.duration_sec))
                                  : -1LL;
        const std::string artist_clean = sanitize_single_line(t.artist);
        const std::string title_clean = sanitize_single_line(t.title);
        const std::string display = artist_clean.empty()
                                        ? title_clean
                                        : (artist_clean + " - " + title_clean);

        oss << "#EXTINF:" << dur << "," << display << "\n";
        oss << "#EXTBETTERAM:bpm=" << format_fixed(t.bpm, 1)
            << ",key=" << sanitize_single_line(t.camelot_key)
            << ",energy=" << format_fixed(std::clamp(t.energy, 0.0, 1.0), 2)
            << ",lufs=" << format_fixed(t.loudness_lufs, 1) << "\n";

        if (!t.track_id.empty()) {
            oss << sanitize_single_line(t.track_id) << "\n";
        } else {
            oss << display << "\n";
        }
    }
    return oss.str();
}

std::string export_dj_set_csv(const std::vector<AnalyzedTrackEntry>& tracks) {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << "position,track_id,title,artist,album,bpm,camelot_key,energy,loudness_lufs,duration_sec\n";
    for (std::size_t i = 0u; i < tracks.size(); ++i) {
        const auto& t = tracks[i];
        oss << (i + 1u) << ","
            << csv_escape(t.track_id) << ","
            << csv_escape(t.title) << ","
            << csv_escape(t.artist) << ","
            << csv_escape(t.album) << ","
            << format_fixed(t.bpm, 2) << ","
            << csv_escape(t.camelot_key) << ","
            << format_fixed(std::clamp(t.energy, 0.0, 1.0), 3) << ","
            << format_fixed(t.loudness_lufs, 2) << ","
            << format_fixed(std::max(0.0, t.duration_sec), 2) << "\n";
    }
    return oss.str();
}

std::string export_dj_set_json(
    const std::vector<AnalyzedTrackEntry>& tracks,
    std::string_view set_title) {
    double total_duration = 0.0;
    double bpm_sum = 0.0;
    std::size_t bpm_count = 0u;

    json arr = json::array();
    for (std::size_t i = 0u; i < tracks.size(); ++i) {
        const auto& t = tracks[i];
        total_duration += std::max(0.0, t.duration_sec);
        if (t.bpm > 0.0) {
            bpm_sum += t.bpm;
            ++bpm_count;
        }
        arr.push_back(json{
            {"position", i + 1u},
            {"track_id", t.track_id},
            {"title", t.title},
            {"artist", t.artist},
            {"album", t.album},
            {"bpm", t.bpm},
            {"camelot_key", t.camelot_key},
            {"energy", std::clamp(t.energy, 0.0, 1.0)},
            {"loudness_lufs", t.loudness_lufs},
            {"duration_sec", std::max(0.0, t.duration_sec)},
        });
    }

    const json root{
        {"schema", "betteram.dj_set.v1"},
        {"set_title", std::string(set_title)},
        {"track_count", tracks.size()},
        {"total_duration_sec", total_duration},
        {"avg_bpm", bpm_count > 0u ? (bpm_sum / static_cast<double>(bpm_count)) : 0.0},
        {"tracks", std::move(arr)},
    };
    return root.dump(2);
}

bool write_export_file(
    const std::filesystem::path& path,
    std::string_view content,
    std::string* error_out) {
    if (path.empty()) {
        if (error_out != nullptr) {
            *error_out = "Export path must not be empty";
        }
        return false;
    }

    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
        if (ec) {
            if (error_out != nullptr) {
                *error_out = "Failed to create directory '" + path.parent_path().string() + "': " + ec.message();
            }
            return false;
        }
    }

    std::filesystem::path tmp_path = path;
    tmp_path += ".tmp";

    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            if (error_out != nullptr) {
                *error_out = "Unable to open temporary file for writing: " + tmp_path.string();
            }
            return false;
        }
        if (!content.empty()) {
            ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
        }
        ofs.flush();
        if (!ofs.good()) {
            if (error_out != nullptr) {
                *error_out = "Failed while writing temporary file: " + tmp_path.string();
            }
            ofs.close();
            std::error_code rm_ec;
            std::filesystem::remove(tmp_path, rm_ec);
            return false;
        }
    }

    std::filesystem::rename(tmp_path, path, ec);
    if (ec) {
        // Fallback for filesystems where rename refuses to overwrite an existing destination.
        std::error_code rm_dest_ec;
        std::filesystem::remove(path, rm_dest_ec);
        ec.clear();
        std::filesystem::rename(tmp_path, path, ec);
        if (ec) {
            if (error_out != nullptr) {
                *error_out = "Failed to atomically rename '" + tmp_path.string() + "' to '" +
                             path.string() + "': " + ec.message();
            }
            std::error_code rm_tmp_ec;
            std::filesystem::remove(tmp_path, rm_tmp_ec);
            return false;
        }
    }
    return true;
}

// --- TrackMemoryStore ---

TrackMemoryStore::TrackMemoryStore()
    : memory_path_(default_memory_path()),
      analyzed_library_path_(default_analyzed_library_path()) {}

TrackMemoryStore::TrackMemoryStore(
    std::filesystem::path memory_json_path,
    std::filesystem::path analyzed_library_path)
    : memory_path_(memory_json_path.empty() ? default_memory_path() : std::move(memory_json_path)),
      analyzed_library_path_(
          !analyzed_library_path.empty()
              ? std::move(analyzed_library_path)
              : (memory_path_.has_parent_path()
                     ? (memory_path_.parent_path() / "analyzed_library.json")
                     : default_analyzed_library_path())) {}

std::filesystem::path TrackMemoryStore::default_memory_path() {
    return default_betteram_home_dir() / "track_memory.json";
}

std::filesystem::path TrackMemoryStore::default_analyzed_library_path() {
    return default_betteram_home_dir() / "analyzed_library.json";
}

std::string TrackMemoryStore::make_track_key(std::string_view title, std::string_view artist) {
    std::string out = normalize_key_part(title);
    out.push_back('|');
    out += normalize_key_part(artist);
    return out;
}

bool TrackMemoryStore::load(std::string* error_out) {
    std::map<std::string, TrackMemoryRecord, std::less<>> loaded_records;
    std::map<std::string, AnalyzedTrackEntry, std::less<>> loaded_library;

    std::error_code ec;
    if (std::filesystem::exists(memory_path_, ec) && std::filesystem::is_regular_file(memory_path_, ec)) {
        std::string raw;
        if (!read_file_to_string(memory_path_, raw, error_out)) {
            return false;
        }
        const json parsed = json::parse(raw.begin(), raw.end(), nullptr, false);
        if (parsed.is_discarded() || !parsed.is_object()) {
            if (error_out != nullptr) {
                *error_out = "Malformed JSON in track memory file: " + memory_path_.string();
            }
            return false;
        }

        const auto rec_it = parsed.find("records");
        if (rec_it != parsed.end() && rec_it->is_array()) {
            for (const auto& item : *rec_it) {
                if (!item.is_object()) {
                    continue;
                }
                TrackMemoryRecord rec{};
                rec.track_key = json_get_string(item, "track_key");
                if (rec.track_key.empty()) {
                    continue;
                }
                rec.title = json_get_string(item, "title");
                rec.artist = json_get_string(item, "artist");

                const auto cues_it = item.find("cues");
                if (cues_it != item.end() && cues_it->is_array()) {
                    for (const auto& c : *cues_it) {
                        if (!c.is_object()) {
                            continue;
                        }
                        rec.cues.push_back(TrackCueMarker{
                            .label = json_get_string(c, "label"),
                            .time_sec = std::max(0.0, json_get_double(c, "time_sec", 0.0)),
                        });
                    }
                }

                const auto loop_it = item.find("ab_loop");
                if (loop_it != item.end() && loop_it->is_object()) {
                    rec.ab_loop.a_sec = std::max(0.0, json_get_double(*loop_it, "a_sec", 0.0));
                    rec.ab_loop.b_sec = std::max(0.0, json_get_double(*loop_it, "b_sec", 0.0));
                    rec.ab_loop.enabled = json_get_bool(*loop_it, "enabled", false);
                    rec.ab_loop.label = json_get_string(*loop_it, "label");
                }

                const auto dsp_it = item.find("dsp_override");
                if (dsp_it != item.end() && dsp_it->is_object()) {
                    rec.dsp_override.has_override = json_get_bool(*dsp_it, "has_override", false);
                    rec.dsp_override.speed_ratio = std::clamp(
                        json_get_float(*dsp_it, "speed_ratio", 1.0f), 0.5f, 2.0f);
                    rec.dsp_override.bass_boost_db = std::clamp(
                        json_get_float(*dsp_it, "bass_boost_db", 0.0f), -12.0f, 24.0f);
                    rec.dsp_override.eq_preset_id = json_get_string(*dsp_it, "eq_preset_id");
                }

                loaded_records[rec.track_key] = std::move(rec);
            }
        }
    }

    ec.clear();
    if (std::filesystem::exists(analyzed_library_path_, ec) &&
        std::filesystem::is_regular_file(analyzed_library_path_, ec)) {
        std::string raw;
        if (!read_file_to_string(analyzed_library_path_, raw, error_out)) {
            return false;
        }
        const json parsed = json::parse(raw.begin(), raw.end(), nullptr, false);
        if (parsed.is_discarded() || !parsed.is_object()) {
            if (error_out != nullptr) {
                *error_out = "Malformed JSON in analyzed library file: " + analyzed_library_path_.string();
            }
            return false;
        }

        const auto tracks_it = parsed.find("tracks");
        if (tracks_it != parsed.end() && tracks_it->is_array()) {
            for (const auto& item : *tracks_it) {
                if (!item.is_object()) {
                    continue;
                }
                AnalyzedTrackEntry entry{};
                entry.track_id = json_get_string(item, "track_id");
                entry.title = json_get_string(item, "title");
                entry.artist = json_get_string(item, "artist");
                entry.album = json_get_string(item, "album");
                entry.bpm = std::max(0.0, json_get_double(item, "bpm", 0.0));
                entry.camelot_key = json_get_string(item, "camelot_key");
                entry.energy = std::clamp(json_get_double(item, "energy", 0.5), 0.0, 1.0);
                entry.loudness_lufs = json_get_double(item, "loudness_lufs", -14.0);
                entry.duration_sec = std::max(0.0, json_get_double(item, "duration_sec", 0.0));

                std::string key = !entry.track_id.empty()
                                      ? entry.track_id
                                      : make_track_key(entry.title, entry.artist);
                if (key.empty() || key == "|") {
                    continue;
                }
                if (entry.track_id.empty()) {
                    entry.track_id = key;
                }
                loaded_library[std::move(key)] = std::move(entry);
            }
        }
    }

    std::lock_guard<std::mutex> lock(mutex_);
    records_ = std::move(loaded_records);
    analyzed_library_ = std::move(loaded_library);
    return true;
}

bool TrackMemoryStore::save(std::string* error_out) const {
    std::vector<TrackMemoryRecord> rec_snapshot;
    std::vector<AnalyzedTrackEntry> lib_snapshot;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        rec_snapshot.reserve(records_.size());
        for (const auto& [k, rec] : records_) {
            static_cast<void>(k);
            rec_snapshot.push_back(rec);
        }
        lib_snapshot.reserve(analyzed_library_.size());
        for (const auto& [k, entry] : analyzed_library_) {
            static_cast<void>(k);
            lib_snapshot.push_back(entry);
        }
    }

    json rec_arr = json::array();
    for (const auto& rec : rec_snapshot) {
        json cues_arr = json::array();
        for (const auto& c : rec.cues) {
            cues_arr.push_back(json{
                {"label", c.label},
                {"time_sec", c.time_sec},
            });
        }
        rec_arr.push_back(json{
            {"track_key", rec.track_key},
            {"title", rec.title},
            {"artist", rec.artist},
            {"cues", std::move(cues_arr)},
            {"ab_loop", json{
                            {"a_sec", rec.ab_loop.a_sec},
                            {"b_sec", rec.ab_loop.b_sec},
                            {"enabled", rec.ab_loop.enabled},
                            {"label", rec.ab_loop.label},
                        }},
            {"dsp_override", json{
                                 {"has_override", rec.dsp_override.has_override},
                                 {"speed_ratio", rec.dsp_override.speed_ratio},
                                 {"bass_boost_db", rec.dsp_override.bass_boost_db},
                                 {"eq_preset_id", rec.dsp_override.eq_preset_id},
                             }},
        });
    }

    const json mem_root{
        {"schema", "betteram.track_memory.v1"},
        {"records", std::move(rec_arr)},
    };
    if (!write_export_file(memory_path_, mem_root.dump(2), error_out)) {
        return false;
    }

    json lib_arr = json::array();
    for (const auto& e : lib_snapshot) {
        lib_arr.push_back(json{
            {"track_id", e.track_id},
            {"title", e.title},
            {"artist", e.artist},
            {"album", e.album},
            {"bpm", e.bpm},
            {"camelot_key", e.camelot_key},
            {"energy", e.energy},
            {"loudness_lufs", e.loudness_lufs},
            {"duration_sec", e.duration_sec},
        });
    }

    const json lib_root{
        {"schema", "betteram.analyzed_library.v1"},
        {"tracks", std::move(lib_arr)},
    };
    return write_export_file(analyzed_library_path_, lib_root.dump(2), error_out);
}

std::optional<TrackMemoryRecord> TrackMemoryStore::get_record(std::string_view key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = records_.find(key);
    if (it == records_.end()) {
        return std::nullopt;
    }
    return it->second;
}

bool TrackMemoryStore::add_cue(
    std::string_view key,
    std::string_view title,
    std::string_view artist,
    std::string_view label,
    double time_sec) {
    if (key.empty()) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    auto& rec = records_[std::string(key)];
    if (rec.track_key.empty()) {
        rec.track_key = std::string(key);
    }
    if (!title.empty()) {
        rec.title = std::string(title);
    }
    if (!artist.empty()) {
        rec.artist = std::string(artist);
    }

    std::string cue_label = std::string(trim_view(label));
    if (cue_label.empty()) {
        cue_label = "Cue " + std::to_string(rec.cues.size() + 1u);
    }

    rec.cues.push_back(TrackCueMarker{
        .label = std::move(cue_label),
        .time_sec = std::max(0.0, time_sec),
    });

    std::stable_sort(
        rec.cues.begin(),
        rec.cues.end(),
        [](const TrackCueMarker& a, const TrackCueMarker& b) {
            return a.time_sec < b.time_sec;
        });
    return true;
}

bool TrackMemoryStore::remove_cue(std::string_view key, std::size_t index) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = records_.find(key);
    if (it == records_.end() || index >= it->second.cues.size()) {
        return false;
    }
    it->second.cues.erase(it->second.cues.begin() + static_cast<std::ptrdiff_t>(index));
    return true;
}

bool TrackMemoryStore::set_ab_loop(
    std::string_view key,
    std::string_view title,
    std::string_view artist,
    const SavedAbLoop& loop) {
    if (key.empty()) {
        return false;
    }

    SavedAbLoop sanitized = loop;
    sanitized.a_sec = std::max(0.0, sanitized.a_sec);
    sanitized.b_sec = std::max(0.0, sanitized.b_sec);
    if (sanitized.b_sec > 0.0 && sanitized.b_sec < sanitized.a_sec) {
        std::swap(sanitized.a_sec, sanitized.b_sec);
    }

    std::lock_guard<std::mutex> lock(mutex_);
    auto& rec = records_[std::string(key)];
    if (rec.track_key.empty()) {
        rec.track_key = std::string(key);
    }
    if (!title.empty()) {
        rec.title = std::string(title);
    }
    if (!artist.empty()) {
        rec.artist = std::string(artist);
    }
    rec.ab_loop = std::move(sanitized);
    return true;
}

bool TrackMemoryStore::set_dsp_override(
    std::string_view key,
    std::string_view title,
    std::string_view artist,
    const TrackDspOverride& ov) {
    if (key.empty()) {
        return false;
    }

    TrackDspOverride sanitized = ov;
    sanitized.speed_ratio = std::clamp(sanitized.speed_ratio, 0.5f, 2.0f);
    sanitized.bass_boost_db = std::clamp(sanitized.bass_boost_db, -12.0f, 24.0f);

    std::lock_guard<std::mutex> lock(mutex_);
    auto& rec = records_[std::string(key)];
    if (rec.track_key.empty()) {
        rec.track_key = std::string(key);
    }
    if (!title.empty()) {
        rec.title = std::string(title);
    }
    if (!artist.empty()) {
        rec.artist = std::string(artist);
    }
    rec.dsp_override = std::move(sanitized);
    return true;
}

std::vector<TrackMemoryRecord> TrackMemoryStore::list_all_records() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<TrackMemoryRecord> out;
    out.reserve(records_.size());
    for (const auto& [k, rec] : records_) {
        static_cast<void>(k);
        out.push_back(rec);
    }
    return out;
}

bool TrackMemoryStore::upsert_analyzed_track(const AnalyzedTrackEntry& entry) {
    std::string key = !entry.track_id.empty()
                          ? entry.track_id
                          : make_track_key(entry.title, entry.artist);
    if (key.empty() || key == "|") {
        return false;
    }

    AnalyzedTrackEntry sanitized = entry;
    if (sanitized.track_id.empty()) {
        sanitized.track_id = key;
    }
    sanitized.bpm = std::max(0.0, sanitized.bpm);
    sanitized.energy = std::clamp(sanitized.energy, 0.0, 1.0);
    sanitized.duration_sec = std::max(0.0, sanitized.duration_sec);

    std::lock_guard<std::mutex> lock(mutex_);
    analyzed_library_[std::move(key)] = std::move(sanitized);
    return true;
}

std::vector<AnalyzedTrackEntry> TrackMemoryStore::list_analyzed_tracks() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<AnalyzedTrackEntry> out;
    out.reserve(analyzed_library_.size());
    for (const auto& [k, entry] : analyzed_library_) {
        static_cast<void>(k);
        out.push_back(entry);
    }
    std::sort(
        out.begin(),
        out.end(),
        [](const AnalyzedTrackEntry& a, const AnalyzedTrackEntry& b) {
            if (a.artist != b.artist) {
                return a.artist < b.artist;
            }
            if (a.title != b.title) {
                return a.title < b.title;
            }
            return a.track_id < b.track_id;
        });
    return out;
}

} // namespace betteram::core
