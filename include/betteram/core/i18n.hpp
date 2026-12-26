#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace betteram::core {

struct LanguageInfo {
    std::string code;         // e.g. "en", "ar", "zh-CN"
    std::string native_name;  // e.g. "English", "العربية", "简体中文"
    std::string english_name; // e.g. "English", "Arabic", "Chinese (Simplified)"
    bool rtl{false};
};

// Thread-safe 11-language zero-restart localization engine with optional JSON override packs
// loaded from %USERPROFILE%\.betteram\locales\<code>.json.
class LocalizationManager {
public:
    LocalizationManager();

    LocalizationManager(const LocalizationManager&) = delete;
    LocalizationManager& operator=(const LocalizationManager&) = delete;

    [[nodiscard]] static LocalizationManager& instance();
    [[nodiscard]] static std::filesystem::path default_locales_dir();

    [[nodiscard]] std::vector<LanguageInfo> available_languages() const;

    // Switches active language at runtime (zero restart). Accepts exact code ("zh-CN"),
    // case-insensitive variants ("zh_cn", "FR"), or primary subtag ("en-US" -> "en").
    // Returns false if code does not match any supported language.
    bool set_language(std::string_view code);

    [[nodiscard]] std::string current_language() const;
    [[nodiscard]] bool is_rtl() const;

    // Loads optional <code>.json override packs from locales_dir (flat {"key": "value"} or
    // {"strings": {"key": "value"}}). Malformed files are safely ignored.
    void load_user_overrides_from_dir(const std::filesystem::path& locales_dir);
    void clear_user_overrides();

    // Resolves key in order:
    //   1) user override for current language
    //   2) built-in string for current language
    //   3) user override for "en"
    //   4) built-in string for "en"
    //   5) fallback_en (if non-empty)
    //   6) key itself
    [[nodiscard]] std::string tr(std::string_view key, std::string_view fallback_en = {}) const;

private:
    using StringTable = std::map<std::string, std::string, std::less<>>;

    [[nodiscard]] std::string resolve_language_code_locked(std::string_view code) const;
    void init_builtin_catalogs();

    mutable std::mutex mutex_;
    std::vector<LanguageInfo> languages_;
    std::map<std::string, StringTable, std::less<>> builtin_;
    std::map<std::string, StringTable, std::less<>> overrides_;
    std::string current_code_{"en"};
};

} // namespace betteram::core
