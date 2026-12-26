#include "betteram/core/extensions_engine.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace betteram::core {

namespace {

std::string lower_copy(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) out.push_back(static_cast<char>(std::tolower(c)));
    return out;
}

bool hour_in_window(int hour, int start_h, int end_h) {
    if (start_h < 0 || end_h < 0) return true;
    const int h = std::clamp(hour, 0, 23);
    const int s = std::clamp(start_h, 0, 23);
    const int e = std::clamp(end_h, 0, 23);
    if (s <= e) return (h >= s && h < e);
    return (h >= s || h < e);
}

void fnv1a_mix(std::uint64_t& h, std::uint64_t v) noexcept {
    h ^= v;
    h *= 1099511628211ULL;
}

void fnv1a_str(std::uint64_t& h, std::string_view s) noexcept {
    for (unsigned char c : s) {
        h ^= static_cast<std::uint64_t>(c);
        h *= 1099511628211ULL;
    }
}

} // namespace

std::filesystem::path default_user_extensions_dir() {
#ifdef _WIN32
    char* up = nullptr;
    std::size_t len = 0;
    if (_dupenv_s(&up, &len, "USERPROFILE") == 0 && up && *up) {
        std::filesystem::path p(up);
        std::free(up);
        return p / ".betteram" / "extensions";
    }
    if (up) std::free(up);
#else
    if (const char* up = std::getenv("HOME"); up && *up) {
        return std::filesystem::path(up) / ".betteram" / "extensions";
    }
#endif
    return std::filesystem::current_path() / "extensions";
}

std::uint64_t compute_directory_fingerprint(const std::filesystem::path& dir) {
    std::error_code ec;
    if (dir.empty() || !std::filesystem::exists(dir, ec)) return 0ULL;

    struct FileSig {
        std::string name;
        std::uint64_t size;
        std::int64_t mtime;
    };
    std::vector<FileSig> sigs;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        std::error_code ec2;
        const auto sz = entry.file_size(ec2);
        const auto wt = entry.last_write_time(ec2).time_since_epoch().count();
        sigs.push_back({entry.path().filename().string(), ec2 ? 0ULL : static_cast<std::uint64_t>(sz), static_cast<std::int64_t>(wt)});
    }
    std::sort(sigs.begin(), sigs.end(), [](const FileSig& a, const FileSig& b) { return a.name < b.name; });

    std::uint64_t h = 14695981039346656037ULL;
    fnv1a_mix(h, sigs.size());
    for (const auto& s : sigs) {
        fnv1a_str(h, s.name);
        fnv1a_mix(h, s.size);
        fnv1a_mix(h, static_cast<std::uint64_t>(s.mtime));
    }
    return h;
}

bool extension_has_permission(const LocalExtension& ext, std::string_view perm) {
    for (const auto& p : ext.permissions) {
        if (p == perm) return true;
    }
    return false;
}

std::vector<LocalExtension> load_extensions_from_dir(const std::filesystem::path& dir) {
    std::vector<LocalExtension> out;
    std::error_code ec;
    if (dir.empty() || !std::filesystem::exists(dir, ec)) return out;

    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        if (lower_copy(entry.path().extension().string()) == ".json") {
            files.push_back(entry.path());
        }
    }
    std::sort(files.begin(), files.end());

    for (const auto& fp : files) {
        std::ifstream in(fp, std::ios::binary);
        if (!in) continue;
        std::ostringstream ss;
        ss << in.rdbuf();
        try {
            const auto j = nlohmann::json::parse(ss.str());
            if (!j.is_object()) continue;
            LocalExtension ext{};
            ext.id = j.value("id", fp.stem().string());
            ext.name = j.value("name", ext.id);
            ext.author = j.value("author", "Local");
            ext.version = j.value("version", "1.0.0");
            ext.description = j.value("description", "");
            ext.enabled = j.value("enabled", false);
            ext.source_path = fp;
            if (j.contains("permissions") && j["permissions"].is_array()) {
                for (const auto& p : j["permissions"]) {
                    if (p.is_string()) ext.permissions.push_back(p.get<std::string>());
                }
            }
            if (j.contains("rules") && j["rules"].is_array()) {
                for (const auto& rj : j["rules"]) {
                    if (!rj.is_object()) continue;
                    ExtensionRule r{};
                    r.artist_contains = rj.value("artist_contains", "");
                    r.title_contains = rj.value("title_contains", "");
                    r.album_contains = rj.value("album_contains", "");
                    r.start_hour = rj.value("start_hour", -1);
                    r.end_hour = rj.value("end_hour", -1);
                    r.require_atmos = rj.value("require_atmos", false);
                    r.set_theme_id = rj.value("set_theme_id", "");
                    r.set_theme_scheme = rj.value("set_theme_scheme", "");
                    r.set_dsp_id = rj.value("set_dsp_id", "");
                    r.skip_track = rj.value("skip_track", false);
                    r.toast_message = rj.value("toast_message", "");
                    ext.rules.push_back(std::move(r));
                }
            }
            out.push_back(std::move(ext));
        } catch (...) {
            continue;
        }
    }
    return out;
}

bool save_extension_enabled(const std::filesystem::path& ext_file, bool enabled) {
    std::ifstream in(ext_file, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    in.close();
    try {
        auto j = nlohmann::json::parse(ss.str());
        if (!j.is_object()) return false;
        j["enabled"] = enabled;
        std::ofstream out(ext_file, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out << j.dump(2);
        return out.good();
    } catch (...) {
        return false;
    }
}

int write_starter_extensions(const std::filesystem::path& dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) return 0;

    struct StarterDef {
        const char* filename;
        const char* body;
    };
    const StarterDef starters[] = {
        {
            "night-oled-auto.json",
            R"({
  "id": "night-oled-auto",
  "name": "Late-Night OLED Dimmer",
  "author": "BetterAM",
  "version": "1.0.0",
  "description": "Switches automatically to Pure OLED dark mode between 10 PM and 6 AM.",
  "enabled": false,
  "permissions": ["theme.write", "ui.toast"],
  "rules": [
    {
      "start_hour": 22,
      "end_hour": 6,
      "set_theme_id": "pure-oled",
      "set_theme_scheme": "dark",
      "toast_message": "Late-Night OLED Dimmer active"
    }
  ]
}
)",
        },
        {
            "acoustic-vocal-eq.json",
            R"({
  "id": "acoustic-vocal-eq",
  "name": "Acoustic & Unplugged Vocal Focus",
  "author": "BetterAM",
  "version": "1.0.0",
  "description": "Applies Vocal Clarity EQ automatically whenever an acoustic or unplugged track plays.",
  "enabled": false,
  "permissions": ["playback.read", "audio.dsp"],
  "rules": [
    {
      "title_contains": "acoustic",
      "set_dsp_id": "eq-vocal-clarity"
    },
    {
      "title_contains": "unplugged",
      "set_dsp_id": "eq-vocal-clarity"
    }
  ]
}
)",
        },
        {
            "skip-sped-up-edits.json",
            R"({
  "id": "skip-sped-up-edits",
  "name": "Skip Sped-Up & Nightcore Edits",
  "author": "BetterAM",
  "version": "1.0.0",
  "description": "Automatically skips tracks tagged Sped Up or Nightcore in playlists and radio.",
  "enabled": false,
  "permissions": ["playback.read", "playback.skip", "ui.toast"],
  "rules": [
    {
      "title_contains": "sped up",
      "skip_track": true,
      "toast_message": "Skipped sped-up edit"
    },
    {
      "title_contains": "nightcore",
      "skip_track": true,
      "toast_message": "Skipped nightcore edit"
    }
  ]
}
)",
        },
    };

    int written = 0;
    for (const auto& s : starters) {
        const auto p = dir / s.filename;
        if (std::filesystem::exists(p, ec)) continue;
        std::ofstream out(p, std::ios::binary | std::ios::trunc);
        if (out) {
            out << s.body;
            if (out.good()) ++written;
        }
    }
    return written;
}

std::vector<ExtensionEvalOutcome> evaluate_extensions(
    const std::vector<LocalExtension>& extensions,
    const ExtensionEvalContext& ctx) {
    std::vector<ExtensionEvalOutcome> results;
    const std::string nt = lower_copy(ctx.title);
    const std::string na = lower_copy(ctx.artist);
    const std::string nal = lower_copy(ctx.album);

    for (const auto& ext : extensions) {
        if (!ext.enabled) continue;
        const bool can_read = extension_has_permission(ext, "playback.read");
        const bool can_skip = extension_has_permission(ext, "playback.skip");
        const bool can_dsp = extension_has_permission(ext, "audio.dsp");
        const bool can_theme = extension_has_permission(ext, "theme.write");
        const bool can_toast = extension_has_permission(ext, "ui.toast");

        for (const auto& r : ext.rules) {
            const bool uses_track = !r.artist_contains.empty() || !r.title_contains.empty() ||
                                    !r.album_contains.empty() || r.require_atmos;
            if (uses_track && !can_read) continue;

            if (!r.artist_contains.empty() && na.find(lower_copy(r.artist_contains)) == std::string::npos) continue;
            if (!r.title_contains.empty() && nt.find(lower_copy(r.title_contains)) == std::string::npos) continue;
            if (!r.album_contains.empty() && nal.find(lower_copy(r.album_contains)) == std::string::npos) continue;
            if (r.require_atmos && !ctx.is_atmos) continue;
            if (!hour_in_window(ctx.local_hour, r.start_hour, r.end_hour)) continue;

            ExtensionEvalOutcome o{};
            o.matched_extension_id = ext.id;
            if (can_theme && !r.set_theme_id.empty()) {
                o.set_theme_id = r.set_theme_id;
                o.set_theme_scheme = r.set_theme_scheme;
            }
            if (can_dsp && !r.set_dsp_id.empty()) {
                o.set_dsp_id = r.set_dsp_id;
            }
            if (can_skip && r.skip_track) {
                o.skip_track = true;
            }
            if (can_toast && !r.toast_message.empty()) {
                o.toast_message = r.toast_message;
            }

            if (!o.set_theme_id.empty() || !o.set_dsp_id.empty() || o.skip_track || !o.toast_message.empty()) {
                results.push_back(std::move(o));
                break; // First matching rule per extension wins cleanly
            }
        }
    }
    return results;
}

} // namespace betteram::core
