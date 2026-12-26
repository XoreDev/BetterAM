#include "betteram/core/smart_skip_store.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace betteram::core {

namespace {

std::string trim_copy(std::string_view s) {
    std::size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    std::size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return std::string(s.substr(a, b - a));
}

std::string norm_lower(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    bool prev_space = true;
    for (unsigned char ch : s) {
        if (std::isspace(ch)) {
            if (!prev_space) {
                out.push_back(' ');
                prev_space = true;
            }
        } else {
            out.push_back(static_cast<char>(std::tolower(ch)));
            prev_space = false;
        }
    }
    if (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

bool contains_word_or_phrase(const std::string& hay, std::string_view needle) {
    if (needle.empty() || hay.empty()) return false;
    std::size_t pos = hay.find(needle);
    while (pos != std::string::npos) {
        const bool left_ok = (pos == 0) || !std::isalnum(static_cast<unsigned char>(hay[pos - 1]));
        const std::size_t end = pos + needle.size();
        const bool right_ok = (end >= hay.size()) || !std::isalnum(static_cast<unsigned char>(hay[end]));
        if (left_ok && right_ok) return true;
        pos = hay.find(needle, pos + 1);
    }
    return false;
}

std::int64_t now_unix_sec() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string make_entry_id(ExclusionKind k, std::string_view title, std::string_view artist, std::string_view album) {
    const char* prefix = (k == ExclusionKind::Track) ? "trk:" : (k == ExclusionKind::Artist ? "art:" : "alb:");
    return std::string(prefix) + norm_lower(title) + "|" + norm_lower(artist) + "|" + norm_lower(album);
}

const char* kind_to_string(ExclusionKind k) noexcept {
    switch (k) {
        case ExclusionKind::Track: return "track";
        case ExclusionKind::Artist: return "artist";
        case ExclusionKind::Album: return "album";
    }
    return "track";
}

ExclusionKind string_to_kind(std::string_view s) noexcept {
    if (s == "artist") return ExclusionKind::Artist;
    if (s == "album") return ExclusionKind::Album;
    return ExclusionKind::Track;
}

} // namespace

SmartSkipStore::SmartSkipStore(std::filesystem::path file_path)
    : path_(std::move(file_path)) {}

std::filesystem::path SmartSkipStore::default_store_path() {
#ifdef _WIN32
    char* up = nullptr;
    std::size_t len = 0;
    if (_dupenv_s(&up, &len, "USERPROFILE") == 0 && up && *up) {
        std::filesystem::path p(up);
        std::free(up);
        return p / ".betteram" / "exclusions.json";
    }
    if (up) std::free(up);
#else
    if (const char* up = std::getenv("HOME"); up && *up) {
        return std::filesystem::path(up) / ".betteram" / "exclusions.json";
    }
#endif
    return std::filesystem::current_path() / "exclusions.json";
}

bool SmartSkipStore::load() {
    std::scoped_lock lk(mu_);
    std::error_code ec;
    if (path_.empty() || !std::filesystem::exists(path_, ec)) {
        return false;
    }
    std::ifstream in(path_, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    try {
        const auto j = nlohmann::json::parse(ss.str());
        SmartSkipConfig next{};
        if (j.contains("rules") && j["rules"].is_object()) {
            const auto& r = j["rules"];
            next.rules.enabled = r.value("enabled", true);
            next.rules.skip_live_versions = r.value("skip_live_versions", false);
            next.rules.skip_remixes = r.value("skip_remixes", false);
            next.rules.skip_intros_skits = r.value("skip_intros_skits", false);
            next.rules.skip_short_under_45s = r.value("skip_short_under_45s", false);
            next.rules.skip_clean_edits = r.value("skip_clean_edits", false);
        }
        if (j.contains("entries") && j["entries"].is_array()) {
            for (const auto& item : j["entries"]) {
                if (!item.is_object()) continue;
                ExclusionEntry e{};
                e.kind = string_to_kind(item.value("kind", "track"));
                e.title = trim_copy(item.value("title", ""));
                e.artist = trim_copy(item.value("artist", ""));
                e.album = trim_copy(item.value("album", ""));
                e.created_at_unix = item.value("created_at_unix", std::int64_t{0});
                e.id = item.value("id", std::string{});
                if (e.id.empty()) e.id = make_entry_id(e.kind, e.title, e.artist, e.album);
                if (!e.title.empty() || !e.artist.empty() || !e.album.empty()) {
                    next.entries.push_back(std::move(e));
                }
            }
        }
        cfg_ = std::move(next);
        return true;
    } catch (...) {
        return false;
    }
}

bool SmartSkipStore::save() const {
    std::scoped_lock lk(mu_);
    return save_unlocked();
}

bool SmartSkipStore::save_unlocked() const {
    if (path_.empty()) return false;
    std::error_code ec;
    if (path_.has_parent_path()) {
        std::filesystem::create_directories(path_.parent_path(), ec);
    }
    nlohmann::json j;
    j["schema"] = 1;
    j["rules"] = {
        {"enabled", cfg_.rules.enabled},
        {"skip_live_versions", cfg_.rules.skip_live_versions},
        {"skip_remixes", cfg_.rules.skip_remixes},
        {"skip_intros_skits", cfg_.rules.skip_intros_skits},
        {"skip_short_under_45s", cfg_.rules.skip_short_under_45s},
        {"skip_clean_edits", cfg_.rules.skip_clean_edits},
    };
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& e : cfg_.entries) {
        arr.push_back({
            {"id", e.id},
            {"kind", kind_to_string(e.kind)},
            {"title", e.title},
            {"artist", e.artist},
            {"album", e.album},
            {"created_at_unix", e.created_at_unix},
        });
    }
    j["entries"] = std::move(arr);

    const auto tmp = path_.parent_path() / (path_.filename().string() + ".tmp");
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out << j.dump(2);
        if (!out.good()) return false;
    }
    std::filesystem::rename(tmp, path_, ec);
    if (ec) {
        std::filesystem::remove(path_, ec);
        ec.clear();
        std::filesystem::rename(tmp, path_, ec);
        return !ec;
    }
    return true;
}

SmartSkipConfig SmartSkipStore::snapshot() const {
    std::scoped_lock lk(mu_);
    return cfg_;
}

void SmartSkipStore::set_rules(const SmartSkipRules& rules) {
    std::scoped_lock lk(mu_);
    cfg_.rules = rules;
    static_cast<void>(save_unlocked());
}

bool SmartSkipStore::add_track(std::string_view title, std::string_view artist, std::string_view album) {
    const std::string t = trim_copy(title);
    const std::string a = trim_copy(artist);
    const std::string al = trim_copy(album);
    if (t.empty()) return false;
    const std::string id = make_entry_id(ExclusionKind::Track, t, a, "");
    std::scoped_lock lk(mu_);
    for (const auto& existing : cfg_.entries) {
        if (existing.id == id) return false;
    }
    cfg_.entries.insert(cfg_.entries.begin(), ExclusionEntry{id, ExclusionKind::Track, t, a, al, now_unix_sec()});
    return save_unlocked();
}

bool SmartSkipStore::add_artist(std::string_view artist) {
    const std::string a = trim_copy(artist);
    if (a.empty()) return false;
    const std::string id = make_entry_id(ExclusionKind::Artist, "", a, "");
    std::scoped_lock lk(mu_);
    for (const auto& existing : cfg_.entries) {
        if (existing.id == id) return false;
    }
    cfg_.entries.insert(cfg_.entries.begin(), ExclusionEntry{id, ExclusionKind::Artist, "", a, "", now_unix_sec()});
    return save_unlocked();
}

bool SmartSkipStore::add_album(std::string_view album, std::string_view artist) {
    const std::string al = trim_copy(album);
    const std::string a = trim_copy(artist);
    if (al.empty()) return false;
    const std::string id = make_entry_id(ExclusionKind::Album, "", a, al);
    std::scoped_lock lk(mu_);
    for (const auto& existing : cfg_.entries) {
        if (existing.id == id) return false;
    }
    cfg_.entries.insert(cfg_.entries.begin(), ExclusionEntry{id, ExclusionKind::Album, "", a, al, now_unix_sec()});
    return save_unlocked();
}

bool SmartSkipStore::remove_by_id(std::string_view id) {
    std::scoped_lock lk(mu_);
    const auto old_n = cfg_.entries.size();
    cfg_.entries.erase(
        std::remove_if(cfg_.entries.begin(), cfg_.entries.end(),
                       [&](const ExclusionEntry& e) { return e.id == id; }),
        cfg_.entries.end());
    if (cfg_.entries.size() == old_n) return false;
    return save_unlocked();
}

void SmartSkipStore::clear_entries() {
    std::scoped_lock lk(mu_);
    cfg_.entries.clear();
    static_cast<void>(save_unlocked());
}

SkipDecision SmartSkipStore::evaluate_track(
    std::string_view title,
    std::string_view artist,
    std::string_view album,
    double duration_sec) const {
    std::scoped_lock lk(mu_);
    return evaluate_unlocked(title, artist, album, duration_sec);
}

SkipDecision SmartSkipStore::evaluate_unlocked(
    std::string_view title,
    std::string_view artist,
    std::string_view album,
    double duration_sec) const {
    if (!cfg_.rules.enabled) return {};
    const std::string nt = norm_lower(title);
    const std::string na = norm_lower(artist);
    const std::string nal = norm_lower(album);
    if (nt.empty() && na.empty()) return {};

    // 1. Explicit exclusion entries (track, artist, album)
    for (const auto& e : cfg_.entries) {
        if (e.kind == ExclusionKind::Track) {
            const std::string et = norm_lower(e.title);
            const std::string ea = norm_lower(e.artist);
            if (!et.empty() && nt == et && (ea.empty() || na.find(ea) != std::string::npos || ea.find(na) != std::string::npos)) {
                return {true, "Blocked track: " + e.title, false};
            }
        } else if (e.kind == ExclusionKind::Artist) {
            const std::string ea = norm_lower(e.artist);
            if (!ea.empty() && !na.empty() && (na == ea || contains_word_or_phrase(na, ea))) {
                return {true, "Blocked artist: " + e.artist, false};
            }
        } else if (e.kind == ExclusionKind::Album) {
            const std::string eal = norm_lower(e.album);
            if (!eal.empty() && !nal.empty() && nal == eal) {
                return {true, "Blocked album: " + e.album, false};
            }
        }
    }

    // 2. Smart version & format rules
    if (cfg_.rules.skip_live_versions) {
        if (contains_word_or_phrase(nt, "live") ||
            contains_word_or_phrase(nt, "unplugged") ||
            contains_word_or_phrase(nt, "in concert") ||
            contains_word_or_phrase(nal, "live at") ||
            contains_word_or_phrase(nal, "live from")) {
            return {true, "Auto-skip rule: Live version", false};
        }
    }
    if (cfg_.rules.skip_remixes) {
        if (contains_word_or_phrase(nt, "remix") ||
            contains_word_or_phrase(nt, "sped up") ||
            contains_word_or_phrase(nt, "slowed") ||
            contains_word_or_phrase(nt, "club mix") ||
            contains_word_or_phrase(nt, "vip mix")) {
            return {true, "Auto-skip rule: Remix or edit", false};
        }
    }
    if (cfg_.rules.skip_intros_skits) {
        if (nt == "intro" || nt == "skit" || nt == "interlude" || nt == "outro" ||
            contains_word_or_phrase(nt, "skit") ||
            contains_word_or_phrase(nt, "interlude") ||
            nt.find("(intro)") != std::string::npos ||
            nt.find("[intro]") != std::string::npos ||
            nt.find("(outro)") != std::string::npos) {
            return {true, "Auto-skip rule: Intro, skit, or interlude", false};
        }
    }
    if (cfg_.rules.skip_clean_edits) {
        if (nt.find("(clean)") != std::string::npos ||
            nt.find("[clean]") != std::string::npos ||
            contains_word_or_phrase(nt, "radio edit") ||
            contains_word_or_phrase(nt, "clean version")) {
            return {true, "Auto-skip rule: Clean or radio edit", false};
        }
    }
    if (cfg_.rules.skip_short_under_45s && duration_sec > 3.0 && duration_sec < 45.0) {
        return {true, "Auto-skip rule: Short track (<45s)", false};
    }

    return {};
}

SkipDecision SmartSkipStore::evaluate_and_record_skip(
    std::string_view title,
    std::string_view artist,
    std::string_view album,
    double duration_sec,
    std::uint64_t now_ms) {
    std::scoped_lock lk(mu_);
    auto d = evaluate_unlocked(title, artist, album, duration_sec);
    if (!d.should_skip) {
        if (now_ms > last_skip_ms_ + 15000ULL) {
            consecutive_skips_ = 0;
        }
        return d;
    }

    const std::string sig = norm_lower(title) + "|" + norm_lower(artist);
    // Debounce identical track while Apple Music finishes advancing
    if (sig == last_skipped_sig_ && now_ms < last_skip_ms_ + 2500ULL) {
        return {false, "", false};
    }
    if (now_ms > last_skip_ms_ + 15000ULL) {
        consecutive_skips_ = 0;
    }
    if (consecutive_skips_ >= 5u) {
        return {false, "Paused auto-skip after 5 consecutive skips", true};
    }

    last_skipped_sig_ = sig;
    last_skip_ms_ = now_ms;
    ++consecutive_skips_;
    return d;
}

void SmartSkipStore::notify_track_played_cleanly() {
    std::scoped_lock lk(mu_);
    consecutive_skips_ = 0;
}

std::string SmartSkipStore::export_json() const {
    std::scoped_lock lk(mu_);
    nlohmann::json j;
    j["schema"] = 1;
    j["rules"] = {
        {"enabled", cfg_.rules.enabled},
        {"skip_live_versions", cfg_.rules.skip_live_versions},
        {"skip_remixes", cfg_.rules.skip_remixes},
        {"skip_intros_skits", cfg_.rules.skip_intros_skits},
        {"skip_short_under_45s", cfg_.rules.skip_short_under_45s},
        {"skip_clean_edits", cfg_.rules.skip_clean_edits},
    };
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& e : cfg_.entries) {
        arr.push_back({
            {"id", e.id},
            {"kind", kind_to_string(e.kind)},
            {"title", e.title},
            {"artist", e.artist},
            {"album", e.album},
            {"created_at_unix", e.created_at_unix},
        });
    }
    j["entries"] = std::move(arr);
    return j.dump(2);
}

bool SmartSkipStore::import_json(std::string_view json_text, bool merge, std::string* out_error) {
    try {
        const auto j = nlohmann::json::parse(json_text);
        if (!j.is_object()) {
            if (out_error) *out_error = "JSON root must be an object.";
            return false;
        }
        std::scoped_lock lk(mu_);
        if (!merge) {
            cfg_.entries.clear();
        }
        if (j.contains("rules") && j["rules"].is_object()) {
            const auto& r = j["rules"];
            cfg_.rules.enabled = r.value("enabled", cfg_.rules.enabled);
            cfg_.rules.skip_live_versions = r.value("skip_live_versions", cfg_.rules.skip_live_versions);
            cfg_.rules.skip_remixes = r.value("skip_remixes", cfg_.rules.skip_remixes);
            cfg_.rules.skip_intros_skits = r.value("skip_intros_skits", cfg_.rules.skip_intros_skits);
            cfg_.rules.skip_short_under_45s = r.value("skip_short_under_45s", cfg_.rules.skip_short_under_45s);
            cfg_.rules.skip_clean_edits = r.value("skip_clean_edits", cfg_.rules.skip_clean_edits);
        }
        if (j.contains("entries") && j["entries"].is_array()) {
            for (const auto& item : j["entries"]) {
                if (!item.is_object()) continue;
                ExclusionEntry e{};
                e.kind = string_to_kind(item.value("kind", "track"));
                e.title = trim_copy(item.value("title", ""));
                e.artist = trim_copy(item.value("artist", ""));
                e.album = trim_copy(item.value("album", ""));
                e.created_at_unix = item.value("created_at_unix", now_unix_sec());
                e.id = item.value("id", std::string{});
                if (e.id.empty()) e.id = make_entry_id(e.kind, e.title, e.artist, e.album);
                if (e.title.empty() && e.artist.empty() && e.album.empty()) continue;
                const bool dup = std::any_of(cfg_.entries.begin(), cfg_.entries.end(),
                                             [&](const ExclusionEntry& x) { return x.id == e.id; });
                if (!dup) cfg_.entries.push_back(std::move(e));
            }
        }
        return save_unlocked();
    } catch (const std::exception& ex) {
        if (out_error) *out_error = ex.what();
        return false;
    }
}

} // namespace betteram::core
