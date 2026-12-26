#include "betteram/core/bookmarks_store.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iomanip>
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

std::string lower_copy(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) out.push_back(static_cast<char>(std::tolower(c)));
    return out;
}

std::int64_t now_unix_sec() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

} // namespace

std::string format_bookmark_timestamp(double sec) {
    if (!std::isfinite(sec) || sec < 0.0) return "";
    const int total = static_cast<int>(std::floor(sec + 0.5));
    const int mins = total / 60;
    const int rem = total % 60;
    std::ostringstream ss;
    ss << mins << ":" << std::setw(2) << std::setfill('0') << rem;
    return ss.str();
}

BookmarksStore::BookmarksStore(std::filesystem::path file_path)
    : path_(std::move(file_path)) {}

std::filesystem::path BookmarksStore::default_store_path() {
#ifdef _WIN32
    char* up = nullptr;
    std::size_t len = 0;
    if (_dupenv_s(&up, &len, "USERPROFILE") == 0 && up && *up) {
        std::filesystem::path p(up);
        std::free(up);
        return p / ".betteram" / "bookmarks.json";
    }
    if (up) std::free(up);
#else
    if (const char* up = std::getenv("HOME"); up && *up) {
        return std::filesystem::path(up) / ".betteram" / "bookmarks.json";
    }
#endif
    return std::filesystem::current_path() / "bookmarks.json";
}

bool BookmarksStore::load() {
    std::scoped_lock lk(mu_);
    std::error_code ec;
    if (path_.empty() || !std::filesystem::exists(path_, ec)) return false;
    std::ifstream in(path_, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    try {
        const auto j = nlohmann::json::parse(ss.str());
        if (!j.is_object() || !j.contains("bookmarks") || !j["bookmarks"].is_array()) return false;
        std::vector<BookmarkEntry> loaded;
        for (const auto& item : j["bookmarks"]) {
            if (!item.is_object()) continue;
            BookmarkEntry b{};
            b.id = item.value("id", std::string{});
            b.title = trim_copy(item.value("title", ""));
            b.artist = trim_copy(item.value("artist", ""));
            b.album = trim_copy(item.value("album", ""));
            b.timestamp_sec = item.value("timestamp_sec", -1.0);
            b.note = trim_copy(item.value("note", ""));
            b.created_at_unix = item.value("created_at_unix", std::int64_t{0});
            if (b.title.empty()) continue;
            if (b.id.empty()) {
                b.id = "bm_" + std::to_string(loaded.size() + 1u) + "_" + std::to_string(b.created_at_unix);
            }
            loaded.push_back(std::move(b));
        }
        entries_ = std::move(loaded);
        return true;
    } catch (...) {
        return false;
    }
}

bool BookmarksStore::save() const {
    std::scoped_lock lk(mu_);
    return save_unlocked();
}

bool BookmarksStore::save_unlocked() const {
    if (path_.empty()) return false;
    std::error_code ec;
    if (path_.has_parent_path()) {
        std::filesystem::create_directories(path_.parent_path(), ec);
    }
    nlohmann::json j;
    j["schema"] = 1;
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& b : entries_) {
        arr.push_back({
            {"id", b.id},
            {"title", b.title},
            {"artist", b.artist},
            {"album", b.album},
            {"timestamp_sec", b.timestamp_sec},
            {"note", b.note},
            {"created_at_unix", b.created_at_unix},
        });
    }
    j["bookmarks"] = std::move(arr);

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

std::vector<BookmarkEntry> BookmarksStore::list() const {
    std::scoped_lock lk(mu_);
    return entries_;
}

bool BookmarksStore::add_bookmark(
    std::string_view title,
    std::string_view artist,
    std::string_view album,
    double timestamp_sec,
    std::string_view note) {
    const std::string t = trim_copy(title);
    const std::string a = trim_copy(artist);
    const std::string al = trim_copy(album);
    const std::string n = trim_copy(note);
    if (t.empty()) return false;

    const double clean_ts = (std::isfinite(timestamp_sec) && timestamp_sec >= 0.0)
        ? std::floor(timestamp_sec * 10.0 + 0.5) / 10.0
        : -1.0;

    std::scoped_lock lk(mu_);
    const std::string lt = lower_copy(t);
    const std::string la = lower_copy(a);
    for (const auto& existing : entries_) {
        if (lower_copy(existing.title) == lt && lower_copy(existing.artist) == la) {
            if (clean_ts < 0.0 && existing.timestamp_sec < 0.0) return false;
            if (clean_ts >= 0.0 && existing.timestamp_sec >= 0.0 &&
                std::abs(existing.timestamp_sec - clean_ts) <= 2.0) {
                return false;
            }
        }
    }

    const std::int64_t ts = now_unix_sec();
    const std::string id = "bm_" + std::to_string(ts) + "_" + std::to_string(entries_.size() + 1u);
    entries_.insert(entries_.begin(), BookmarkEntry{id, t, a, al, clean_ts, n, ts});
    if (entries_.size() > 500u) {
        entries_.resize(500u);
    }
    return save_unlocked();
}

bool BookmarksStore::remove_by_id(std::string_view id) {
    std::scoped_lock lk(mu_);
    const auto old_n = entries_.size();
    entries_.erase(
        std::remove_if(entries_.begin(), entries_.end(),
                       [&](const BookmarkEntry& b) { return b.id == id; }),
        entries_.end());
    if (entries_.size() == old_n) return false;
    return save_unlocked();
}

void BookmarksStore::clear() {
    std::scoped_lock lk(mu_);
    entries_.clear();
    static_cast<void>(save_unlocked());
}

std::string BookmarksStore::export_json() const {
    std::scoped_lock lk(mu_);
    nlohmann::json j;
    j["schema"] = 1;
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& b : entries_) {
        arr.push_back({
            {"id", b.id},
            {"title", b.title},
            {"artist", b.artist},
            {"album", b.album},
            {"timestamp_sec", b.timestamp_sec},
            {"note", b.note},
            {"created_at_unix", b.created_at_unix},
        });
    }
    j["bookmarks"] = std::move(arr);
    return j.dump(2);
}

} // namespace betteram::core
