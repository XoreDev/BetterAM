#pragma once

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace betteram::core {

struct BookmarkEntry {
    std::string id;
    std::string title;
    std::string artist;
    std::string album;
    double timestamp_sec{-1.0}; // < 0 means whole track/item; >= 0 means pinned exact moment
    std::string note;
    std::int64_t created_at_unix{0};
};

[[nodiscard]] std::string format_bookmark_timestamp(double sec);

// Persistent store for saved songs and exact timestamp moment pins (%USERPROFILE%\.betteram\bookmarks.json).
class BookmarksStore {
public:
    explicit BookmarksStore(std::filesystem::path file_path);

    [[nodiscard]] static std::filesystem::path default_store_path();

    bool load();
    bool save() const;

    [[nodiscard]] std::vector<BookmarkEntry> list() const;

    // Adds a track or exact timestamp moment bookmark; deduplicates identical moments within 2 seconds.
    bool add_bookmark(
        std::string_view title,
        std::string_view artist,
        std::string_view album,
        double timestamp_sec,
        std::string_view note = {});

    bool remove_by_id(std::string_view id);
    void clear();

    [[nodiscard]] std::string export_json() const;

private:
    bool save_unlocked() const;

    std::filesystem::path path_;
    mutable std::mutex mu_;
    std::vector<BookmarkEntry> entries_;
};

} // namespace betteram::core
