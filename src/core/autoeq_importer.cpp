#include "betteram/core/autoeq_importer.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <complex>
#include <cstdlib>
#include <fstream>
#include <numbers>
#include <sstream>
#include <unordered_set>
#include <utility>

namespace betteram::core {

namespace {

constexpr double kBiquadEvalSampleRateHz = 48000.0;
constexpr double kDefaultShelfQ = 0.7071067811865475244;
constexpr double kDefaultPeakQ = 1.4142135623730950488;

enum class ParametricFilterKind {
    Peaking,
    LowShelf,
    HighShelf,
};

struct ParametricFilter {
    ParametricFilterKind kind{ParametricFilterKind::Peaking};
    double fc_hz{1000.0};
    double gain_db{0.0};
    double q{kDefaultPeakQ};
    bool use_slope{false};
    double shelf_slope{1.0};
};

struct GraphicPoint {
    double freq_hz{0.0};
    double gain_db{0.0};
};

std::string env_var_string(const char* name) {
#ifdef _MSC_VER
    char* buf = nullptr;
    std::size_t len = 0u;
    if (_dupenv_s(&buf, &len, name) != 0 || buf == nullptr) {
        return {};
    }
    std::string out(buf);
    std::free(buf);
    return out;
#else
    const char* val = std::getenv(name);
    return (val != nullptr) ? std::string(val) : std::string{};
#endif
}

std::string strip_utf8_bom(std::string_view sv) {
    if (sv.size() >= 3u &&
        static_cast<unsigned char>(sv[0]) == 0xEFu &&
        static_cast<unsigned char>(sv[1]) == 0xBBu &&
        static_cast<unsigned char>(sv[2]) == 0xBFu) {
        sv.remove_prefix(3u);
    }
    return std::string(sv);
}

std::string trim_ascii(std::string_view sv) {
    std::size_t start = 0u;
    while (start < sv.size() && std::isspace(static_cast<unsigned char>(sv[start])) != 0) {
        ++start;
    }
    std::size_t end = sv.size();
    while (end > start && std::isspace(static_cast<unsigned char>(sv[end - 1u])) != 0) {
        --end;
    }
    return std::string(sv.substr(start, end - start));
}

std::string to_lower_ascii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char ch : sv) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

std::string to_upper_ascii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char ch : sv) {
        out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(ch))));
    }
    return out;
}

std::string slugify(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    bool prev_dash = false;
    for (char ch : sv) {
        const auto u = static_cast<unsigned char>(ch);
        if (std::isalnum(u) != 0) {
            out.push_back(static_cast<char>(std::tolower(u)));
            prev_dash = false;
        } else if (!out.empty() && !prev_dash) {
            out.push_back('-');
            prev_dash = true;
        }
    }
    while (!out.empty() && out.back() == '-') {
        out.pop_back();
    }
    return out;
}

std::string prettify_stem(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char ch : sv) {
        if (ch == '_' || ch == '-') {
            if (!out.empty() && out.back() != ' ') {
                out.push_back(' ');
            }
        } else {
            out.push_back(ch);
        }
    }
    return trim_ascii(out);
}

std::string strip_line_comment(std::string_view line) {
    for (std::size_t i = 0u; i < line.size(); ++i) {
        if (line[i] == '#') {
            return trim_ascii(line.substr(0u, i));
        }
        if (line[i] == '/' && i + 1u < line.size() && line[i + 1u] == '/') {
            return trim_ascii(line.substr(0u, i));
        }
    }
    return trim_ascii(line);
}

bool parse_double_with_optional_suffix(
    std::string_view token,
    double& out_val,
    std::string& out_suffix_lower) {
    std::string_view sv = token;
    if (!sv.empty() && sv.front() == '+') {
        sv.remove_prefix(1u);
    }
    if (sv.empty()) {
        return false;
    }

    double value = 0.0;
    const char* begin = sv.data();
    const char* end = sv.data() + sv.size();
    const auto res = std::from_chars(begin, end, value);
    if (res.ec != std::errc{} || res.ptr == begin || !std::isfinite(value)) {
        return false;
    }

    out_val = value;
    out_suffix_lower = to_lower_ascii(std::string_view(res.ptr, static_cast<std::size_t>(end - res.ptr)));
    return true;
}

std::vector<std::string> split_whitespace(std::string_view sv) {
    std::vector<std::string> tokens;
    std::size_t i = 0u;
    while (i < sv.size()) {
        while (i < sv.size() && std::isspace(static_cast<unsigned char>(sv[i])) != 0) {
            ++i;
        }
        if (i >= sv.size()) {
            break;
        }
        const std::size_t start = i;
        while (i < sv.size() && std::isspace(static_cast<unsigned char>(sv[i])) == 0) {
            ++i;
        }
        tokens.emplace_back(sv.substr(start, i - start));
    }
    return tokens;
}

// Evaluates exact RBJ Audio EQ Cookbook digital biquad magnitude response 20*log10(|H(e^{jw})|) in dB.
double evaluate_biquad_db(const ParametricFilter& f, double eval_freq_hz) noexcept {
    if (std::abs(f.gain_db) < 1e-6) {
        return 0.0;
    }

    const double fc = std::clamp(f.fc_hz, 10.0, kBiquadEvalSampleRateHz * 0.495);
    const double A = std::pow(10.0, f.gain_db / 40.0);
    const double w0 = 2.0 * std::numbers::pi_v<double> * fc / kBiquadEvalSampleRateHz;
    const double cos_w0 = std::cos(w0);
    const double sin_w0 = std::sin(w0);

    double b0 = 1.0;
    double b1 = 0.0;
    double b2 = 0.0;
    double a0 = 1.0;
    double a1 = 0.0;
    double a2 = 0.0;

    switch (f.kind) {
        case ParametricFilterKind::Peaking: {
            const double q = std::clamp(f.q, 0.05, 50.0);
            const double alpha = sin_w0 / (2.0 * q);
            b0 = 1.0 + alpha * A;
            b1 = -2.0 * cos_w0;
            b2 = 1.0 - alpha * A;
            a0 = 1.0 + alpha / A;
            a1 = -2.0 * cos_w0;
            a2 = 1.0 - alpha / A;
            break;
        }
        case ParametricFilterKind::LowShelf: {
            double alpha = 0.0;
            if (f.use_slope) {
                const double s = std::clamp(f.shelf_slope, 0.1, 2.0);
                const double rad = std::max(0.0, (A + 1.0 / A) * (1.0 / s - 1.0) + 2.0);
                alpha = 0.5 * sin_w0 * std::sqrt(rad);
            } else {
                const double q = std::clamp(f.q, 0.05, 50.0);
                alpha = sin_w0 / (2.0 * q);
            }
            const double two_sqrt_a_alpha = 2.0 * std::sqrt(A) * alpha;
            b0 = A * ((A + 1.0) - (A - 1.0) * cos_w0 + two_sqrt_a_alpha);
            b1 = 2.0 * A * ((A - 1.0) - (A + 1.0) * cos_w0);
            b2 = A * ((A + 1.0) - (A - 1.0) * cos_w0 - two_sqrt_a_alpha);
            a0 = (A + 1.0) + (A - 1.0) * cos_w0 + two_sqrt_a_alpha;
            a1 = -2.0 * ((A - 1.0) + (A + 1.0) * cos_w0);
            a2 = (A + 1.0) + (A - 1.0) * cos_w0 - two_sqrt_a_alpha;
            break;
        }
        case ParametricFilterKind::HighShelf: {
            double alpha = 0.0;
            if (f.use_slope) {
                const double s = std::clamp(f.shelf_slope, 0.1, 2.0);
                const double rad = std::max(0.0, (A + 1.0 / A) * (1.0 / s - 1.0) + 2.0);
                alpha = 0.5 * sin_w0 * std::sqrt(rad);
            } else {
                const double q = std::clamp(f.q, 0.05, 50.0);
                alpha = sin_w0 / (2.0 * q);
            }
            const double two_sqrt_a_alpha = 2.0 * std::sqrt(A) * alpha;
            b0 = A * ((A + 1.0) + (A - 1.0) * cos_w0 + two_sqrt_a_alpha);
            b1 = -2.0 * A * ((A - 1.0) + (A + 1.0) * cos_w0);
            b2 = A * ((A + 1.0) + (A - 1.0) * cos_w0 - two_sqrt_a_alpha);
            a0 = (A + 1.0) - (A - 1.0) * cos_w0 + two_sqrt_a_alpha;
            a1 = 2.0 * ((A - 1.0) - (A + 1.0) * cos_w0);
            a2 = (A + 1.0) - (A - 1.0) * cos_w0 - two_sqrt_a_alpha;
            break;
        }
    }

    const double w = 2.0 * std::numbers::pi_v<double> * eval_freq_hz / kBiquadEvalSampleRateHz;
    const std::complex<double> z1(std::cos(-w), std::sin(-w));
    const std::complex<double> z2 = z1 * z1;
    const std::complex<double> num = b0 + b1 * z1 + b2 * z2;
    const std::complex<double> den = a0 + a1 * z1 + a2 * z2;
    const double mag_sq = std::norm(num) / std::max(1e-30, std::norm(den));
    return 10.0 * std::log10(std::max(1e-12, mag_sq));
}

bool parse_parametric_filter_body(std::string_view body, ParametricFilter& out) {
    const auto tokens = split_whitespace(body);
    if (tokens.size() < 4u) {
        return false;
    }

    std::size_t idx = 0u;
    const std::string state = to_upper_ascii(tokens[idx]);
    if (state == "OFF") {
        return false;
    }
    if (state == "ON") {
        ++idx;
    }
    if (idx >= tokens.size()) {
        return false;
    }

    const std::string type = to_upper_ascii(tokens[idx]);
    ++idx;

    ParametricFilter filt{};
    bool is_shelf = false;
    if (type == "PK" || type == "PEQ") {
        filt.kind = ParametricFilterKind::Peaking;
        filt.q = kDefaultPeakQ;
    } else if (type == "LSC" || type == "LSQ" || type == "LS") {
        filt.kind = ParametricFilterKind::LowShelf;
        filt.q = kDefaultShelfQ;
        is_shelf = true;
    } else if (type == "HSC" || type == "HSQ" || type == "HS") {
        filt.kind = ParametricFilterKind::HighShelf;
        filt.q = kDefaultShelfQ;
        is_shelf = true;
    } else {
        return false;
    }

    // Optional EqualizerAPO slope syntax immediately following LS/HS (e.g. "LS 6 dB Fc ..." or "LS 12 dB Fc ...").
    if (is_shelf && idx < tokens.size()) {
        double slope_val = 0.0;
        std::string slope_suffix;
        if (parse_double_with_optional_suffix(tokens[idx], slope_val, slope_suffix)) {
            if (slope_suffix == "db") {
                filt.use_slope = true;
                filt.shelf_slope = std::clamp(slope_val / 12.0, 0.1, 2.0);
                ++idx;
            } else if (slope_suffix.empty() && idx + 1u < tokens.size() && to_lower_ascii(tokens[idx + 1u]) == "db") {
                filt.use_slope = true;
                filt.shelf_slope = std::clamp(slope_val / 12.0, 0.1, 2.0);
                idx += 2u;
            }
        }
    }

    bool has_fc = false;
    bool has_gain = false;

    while (idx < tokens.size()) {
        const std::string key = to_lower_ascii(tokens[idx]);
        if (key == "fc" && idx + 1u < tokens.size()) {
            double v = 0.0;
            std::string suffix;
            if (parse_double_with_optional_suffix(tokens[idx + 1u], v, suffix)) {
                if (suffix == "khz") {
                    v *= 1000.0;
                    idx += 2u;
                    has_fc = true;
                } else if (suffix.empty() || suffix == "hz") {
                    idx += 2u;
                    if (suffix.empty() && idx < tokens.size()) {
                        const std::string next_u = to_lower_ascii(tokens[idx]);
                        if (next_u == "khz") {
                            v *= 1000.0;
                            ++idx;
                        } else if (next_u == "hz") {
                            ++idx;
                        }
                    }
                    has_fc = true;
                } else {
                    ++idx;
                }
                if (has_fc) {
                    filt.fc_hz = v;
                }
                continue;
            }
        } else if (key == "gain" && idx + 1u < tokens.size()) {
            double v = 0.0;
            std::string suffix;
            if (parse_double_with_optional_suffix(tokens[idx + 1u], v, suffix) &&
                (suffix.empty() || suffix == "db")) {
                idx += 2u;
                if (suffix.empty() && idx < tokens.size() && to_lower_ascii(tokens[idx]) == "db") {
                    ++idx;
                }
                filt.gain_db = v;
                has_gain = true;
                continue;
            }
        } else if (key == "q" && idx + 1u < tokens.size()) {
            double v = 0.0;
            std::string suffix;
            if (parse_double_with_optional_suffix(tokens[idx + 1u], v, suffix) && suffix.empty()) {
                idx += 2u;
                if (v > 0.0) {
                    filt.q = v;
                    filt.use_slope = false;
                }
                continue;
            }
        }
        ++idx;
    }

    if (!has_fc || !has_gain || !(filt.fc_hz > 0.0)) {
        return false;
    }

    out = filt;
    return true;
}

void parse_graphiceq_points(std::string_view payload, std::vector<GraphicPoint>& points) {
    std::size_t pos = 0u;
    while (pos < payload.size()) {
        const std::size_t semi = payload.find(';', pos);
        const std::string_view segment = (semi == std::string_view::npos)
                                             ? payload.substr(pos)
                                             : payload.substr(pos, semi - pos);
        const auto toks = split_whitespace(segment);
        if (toks.size() >= 2u) {
            double freq = 0.0;
            double gain = 0.0;
            std::string freq_suf;
            std::string gain_suf;
            if (parse_double_with_optional_suffix(toks[0], freq, freq_suf) &&
                parse_double_with_optional_suffix(toks[1], gain, gain_suf) &&
                (freq_suf.empty() || freq_suf == "hz" || freq_suf == "khz") &&
                (gain_suf.empty() || gain_suf == "db")) {
                if (freq_suf == "khz") {
                    freq *= 1000.0;
                }
                if (freq > 0.0 && std::isfinite(freq) && std::isfinite(gain)) {
                    points.push_back(GraphicPoint{freq, gain});
                }
            }
        }
        if (semi == std::string_view::npos) {
            break;
        }
        pos = semi + 1u;
    }
}

double interpolate_graphiceq_log_freq(const std::vector<GraphicPoint>& sorted_pts, double freq_hz) noexcept {
    if (sorted_pts.empty()) {
        return 0.0;
    }
    if (sorted_pts.size() == 1u || freq_hz <= sorted_pts.front().freq_hz) {
        return sorted_pts.front().gain_db;
    }
    if (freq_hz >= sorted_pts.back().freq_hz) {
        return sorted_pts.back().gain_db;
    }

    for (std::size_t i = 0u; i + 1u < sorted_pts.size(); ++i) {
        const auto& lo = sorted_pts[i];
        const auto& hi = sorted_pts[i + 1u];
        if (freq_hz >= lo.freq_hz && freq_hz <= hi.freq_hz) {
            const double log_lo = std::log(lo.freq_hz);
            const double log_hi = std::log(hi.freq_hz);
            const double span = log_hi - log_lo;
            if (span <= 1e-12) {
                return hi.gain_db;
            }
            const double t = (std::log(freq_hz) - log_lo) / span;
            return lo.gain_db + t * (hi.gain_db - lo.gain_db);
        }
    }
    return sorted_pts.back().gain_db;
}

} // namespace

std::filesystem::path default_eq_presets_dir() {
    std::string home = env_var_string("USERPROFILE");
    if (home.empty()) {
        home = env_var_string("HOME");
    }
    if (home.empty()) {
        return std::filesystem::path(".betteram") / "eq_presets";
    }
    return std::filesystem::path(home) / ".betteram" / "eq_presets";
}

ImportedEqProfile parse_autoeq_text(
    std::string_view text,
    std::string_view profile_name) {
    ImportedEqProfile profile{};

    std::string clean_name = trim_ascii(profile_name);
    if (clean_name.empty()) {
        clean_name = "Custom AutoEq";
    }
    profile.name = clean_name;

    std::string slug = slugify(clean_name);
    if (slug.empty()) {
        slug = "custom-autoeq";
    }
    profile.id = "autoeq-" + slug;

    const std::string clean_text = strip_utf8_bom(text);
    std::istringstream iss(clean_text);
    std::string raw_line;

    bool has_explicit_preamp = false;
    double explicit_preamp_db = 0.0;
    std::vector<ParametricFilter> parametric_filters;
    std::vector<GraphicPoint> graphic_points;

    while (std::getline(iss, raw_line)) {
        if (!raw_line.empty() && raw_line.back() == '\r') {
            raw_line.pop_back();
        }
        const std::string line = strip_line_comment(raw_line);
        if (line.empty()) {
            continue;
        }

        const std::size_t colon = line.find(':');
        if (colon == std::string::npos) {
            continue;
        }

        const std::string key = to_lower_ascii(trim_ascii(std::string_view(line).substr(0u, colon)));
        const std::string_view rest = std::string_view(line).substr(colon + 1u);

        if (key == "preamp") {
            const auto toks = split_whitespace(rest);
            if (!toks.empty()) {
                double val = 0.0;
                std::string suffix;
                if (parse_double_with_optional_suffix(toks[0], val, suffix) &&
                    (suffix.empty() || suffix == "db")) {
                    explicit_preamp_db = std::clamp(val, -30.0, 12.0);
                    has_explicit_preamp = true;
                }
            }
        } else if (key == "graphiceq") {
            parse_graphiceq_points(rest, graphic_points);
        } else if (key == "filter" || key.rfind("filter ", 0u) == 0u || key.rfind("filter\t", 0u) == 0u) {
            ParametricFilter filt{};
            if (parse_parametric_filter_body(rest, filt)) {
                parametric_filters.push_back(filt);
            }
        }
    }

    const bool has_parametric = !parametric_filters.empty();
    const bool has_graphic = !graphic_points.empty();
    if (!has_parametric && !has_graphic) {
        profile.ok = false;
        profile.error = "No valid AutoEq ParametricEQ filters or GraphicEQ points found.";
        return profile;
    }

    std::array<double, 10> total_gains{};
    if (has_parametric) {
        for (const auto& filt : parametric_filters) {
            for (std::size_t i = 0u; i < kAutoEqIsoBandsHz.size(); ++i) {
                total_gains[i] += evaluate_biquad_db(filt, kAutoEqIsoBandsHz[i]);
            }
        }
    }

    if (has_graphic) {
        std::sort(
            graphic_points.begin(),
            graphic_points.end(),
            [](const GraphicPoint& a, const GraphicPoint& b) noexcept {
                return a.freq_hz < b.freq_hz;
            });

        // Deduplicate identical frequencies by keeping the latest specification.
        std::vector<GraphicPoint> deduped;
        deduped.reserve(graphic_points.size());
        for (const auto& pt : graphic_points) {
            if (!deduped.empty() && std::abs(deduped.back().freq_hz - pt.freq_hz) < 1e-6) {
                deduped.back().gain_db = pt.gain_db;
            } else {
                deduped.push_back(pt);
            }
        }

        for (std::size_t i = 0u; i < kAutoEqIsoBandsHz.size(); ++i) {
            total_gains[i] += interpolate_graphiceq_log_freq(deduped, kAutoEqIsoBandsHz[i]);
        }
    }

    float max_band_gain = 0.0f;
    for (std::size_t i = 0u; i < kAutoEqIsoBandsHz.size(); ++i) {
        const float clamped = static_cast<float>(std::clamp(total_gains[i], -24.0, 24.0));
        profile.band_gains_db[i] = clamped;
        max_band_gain = std::max(max_band_gain, clamped);
    }

    if (has_explicit_preamp) {
        profile.preamp_db = static_cast<float>(explicit_preamp_db);
    } else if (max_band_gain > 0.0f) {
        profile.preamp_db = -max_band_gain;
    } else {
        profile.preamp_db = 0.0f;
    }

    if (has_parametric && has_graphic) {
        profile.format_label = "HybridEQ";
        profile.filter_count = static_cast<int>(parametric_filters.size() + graphic_points.size());
    } else if (has_parametric) {
        profile.format_label = "ParametricEQ";
        profile.filter_count = static_cast<int>(parametric_filters.size());
    } else {
        profile.format_label = "GraphicEQ";
        profile.filter_count = static_cast<int>(graphic_points.size());
    }

    profile.ok = true;
    return profile;
}

ImportedEqProfile load_autoeq_file(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        ImportedEqProfile err{};
        err.source_path = path.string();
        err.ok = false;
        err.error = "Unable to open AutoEq file: " + path.string();
        return err;
    }

    std::ostringstream oss;
    oss << ifs.rdbuf();
    if (ifs.bad()) {
        ImportedEqProfile err{};
        err.source_path = path.string();
        err.ok = false;
        err.error = "Failed while reading AutoEq file: " + path.string();
        return err;
    }

    const std::string stem = prettify_stem(path.stem().string());
    ImportedEqProfile profile = parse_autoeq_text(oss.str(), stem.empty() ? "Custom AutoEq" : stem);
    profile.source_path = path.string();
    return profile;
}

std::vector<ImportedEqProfile> load_user_eq_profiles_from_dir(const std::filesystem::path& dir) {
    std::vector<ImportedEqProfile> results;
    std::error_code ec;
    if (dir.empty() || !std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) {
        return results;
    }

    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) {
            break;
        }
        if (!entry.is_regular_file(ec)) {
            continue;
        }
        const std::string ext = to_lower_ascii(entry.path().extension().string());
        if (ext == ".txt") {
            files.push_back(entry.path());
        }
    }

    std::sort(files.begin(), files.end());

    std::unordered_set<std::string> seen_ids;
    for (const auto& file_path : files) {
        ImportedEqProfile prof = load_autoeq_file(file_path);
        if (!prof.ok) {
            continue;
        }
        std::string unique_id = prof.id;
        int suffix = 2;
        while (!seen_ids.insert(unique_id).second) {
            unique_id = prof.id + "-" + std::to_string(suffix);
            ++suffix;
        }
        prof.id = std::move(unique_id);
        results.push_back(std::move(prof));
    }

    return results;
}

bool write_starter_autoeq_template(
    const std::filesystem::path& dir,
    std::filesystem::path* created_path) {
    if (dir.empty()) {
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        return false;
    }

    const std::filesystem::path target = dir / "Starter_Harman_OverEar_AutoEq.txt";
    std::ofstream ofs(target, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        return false;
    }

    constexpr const char* kTemplate =
        "# BetterAM AutoEq / EqualizerAPO Starter Headphone Profile\n"
        "# Drop any ParametricEQ or GraphicEQ .txt file from AutoEq.app or squig.link into this folder.\n"
        "#\n"
        "# Supported formats:\n"
        "#   ParametricEQ: Preamp: -4.5 dB + Filter N: ON PK/LSC/HSC/LS/HS Fc <Hz> Gain <dB> Q <Q>\n"
        "#   GraphicEQ:    GraphicEQ: 25 3.2; 40 2.8; 100 1.5; 1000 0.0; 8000 -1.5; 16000 0.5\n"
        "\n"
        "Preamp: -4.6 dB\n"
        "Filter 1: ON LSC Fc 105 Hz Gain 4.5 dB Q 0.71\n"
        "Filter 2: ON PK Fc 250 Hz Gain -1.2 dB Q 1.10\n"
        "Filter 3: ON PK Fc 2000 Hz Gain 2.4 dB Q 1.41\n"
        "Filter 4: ON PK Fc 4000 Hz Gain -1.5 dB Q 2.20\n"
        "Filter 5: ON HSC Fc 10000 Hz Gain 1.0 dB Q 0.71\n";

    ofs << kTemplate;
    ofs.flush();
    if (!ofs.good()) {
        return false;
    }

    if (created_path != nullptr) {
        *created_path = target;
    }
    return true;
}

} // namespace betteram::core
