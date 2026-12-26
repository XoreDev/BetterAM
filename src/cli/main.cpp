#include "betteram/core/automix_engine.hpp"
#include "betteram/core/crypto.hpp"
#include "betteram/core/dsp_graph.hpp"
#include "betteram/core/exchange.hpp"
#include "betteram/core/flagship_themes.hpp"
#include "betteram/core/shader_guard.hpp"
#include "betteram/core/state_store.hpp"

#ifdef _WIN32
#include "win/package_attach.hpp"
#endif

#include <nlohmann/json.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

using json = nlohmann::json;

void print_usage() {
    std::cout
        << "Better Apple Music CLI (betteram)\n"
        << "Usage:\n"
        << "  betteram themes                      List & WCAG-audit all built-in themes\n"
        << "  betteram theme set <id> [--scheme dark|light]  Hot-switch active theme live\n"
        << "  betteram theme clear                 Restore stock Apple Music look live\n"
        << "  betteram theme status                Show current active theme and scheme\n"
        << "  betteram exchange <open|close>       Open or close the in-app BetterAM studio\n"
        << "  betteram autoeq <device-name>        Match an audio endpoint to its AutoEQ curve\n"
        << "  betteram init <kind> <id> [dir]      Scaffold a clean starter package\n"
        << "  betteram verify <package-dir>        Validate manifest, Anti-Slop dose caps, shaders & SHA-256\n"
        << "  betteram journal                     Show local SQLite Listening Journal summary\n"
        << "  betteram rig export <out-file>       Export secret-scrubbed .betteram-rig recipe\n";
}

std::string read_text(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

} // namespace

int main(int argc, char** argv) {
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
    if (args.empty() || args[0] == "--help" || args[0] == "-h") {
        print_usage();
        return 0;
    }

    const std::string& cmd = args[0];

    if (cmd == "exchange" && args.size() >= 2) {
#ifdef _WIN32
        const auto root = betteram::win::betteram_data_root();
        betteram::win::migrate_legacy_betteram_data_root();
#else
        const auto root = std::filesystem::path(".betteram");
#endif
        std::error_code ec;
        std::filesystem::create_directories(root, ec);
        betteram::core::StateStore store;
        if (!store.open((root / "betteram.db").string())) {
            std::cerr << "Unable to open BetterAM state DB.\n";
            return 1;
        }
        const auto tick = std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
        if (args[1] == "open") {
            static_cast<void>(store.set_setting("ui.exchange.open", "open:" + tick));
            std::cout << "Opened BetterAM inside Apple Music.\n";
            return 0;
        }
        if (args[1] == "close") {
            static_cast<void>(store.set_setting("ui.exchange.open", "close:" + tick));
            std::cout << "Closed BetterAM.\n";
            return 0;
        }
    }

    if (cmd == "theme" && args.size() >= 2) {
#ifdef _WIN32
        const auto root = betteram::win::betteram_data_root();
        betteram::win::migrate_legacy_betteram_data_root();
#else
        const auto root = std::filesystem::path(".betteram");
#endif
        std::error_code ec;
        std::filesystem::create_directories(root, ec);
        betteram::core::StateStore store;
        if (!store.open((root / "betteram.db").string())) {
            std::cerr << "Unable to open BetterAM state DB.\n";
            return 1;
        }

        const std::string& sub = args[1];
        if (sub == "status") {
            std::cout << "Active theme  : " << store.get_setting("theme.active").value_or("none") << "\n"
                      << "Active scheme : " << store.get_setting("theme.scheme").value_or("dark") << "\n";
            return 0;
        }
        if (sub == "clear") {
            static_cast<void>(store.set_setting("theme.active", "none"));
            std::cout << "Theme cleared (restoring stock Apple Music look).\n";
            return 0;
        }
        if (sub == "set" && args.size() >= 3) {
            const std::string& id = args[2];
            bool known = false;
            for (const auto& t : betteram::core::flagship_theme_specs()) {
                if (t.id == id) { known = true; break; }
            }
            if (!known) {
                std::cerr << "Unknown theme '" << id << "'. Run 'betteram themes' to list installed themes.\n";
                return 1;
            }
            std::string scheme = "dark";
            for (std::size_t i = 3; i < args.size(); ++i) {
                if (args[i] == "--scheme" && i + 1 < args.size()) {
                    scheme = args[i + 1];
                    ++i;
                } else if (args[i] == "dark" || args[i] == "light") {
                    scheme = args[i];
                }
            }
            if (scheme != "dark" && scheme != "light") {
                std::cerr << "--scheme must be 'dark' or 'light'.\n";
                return 1;
            }
            static_cast<void>(store.set_setting("theme.active", id));
            static_cast<void>(store.set_setting("theme.scheme", scheme));
            std::cout << "Active theme set to '" << id << "' (" << scheme << ").\n";
            return 0;
        }
    }

    if (cmd == "themes") {
        const auto themes = betteram::core::flagship_theme_specs();
        for (const auto& t : themes) {
            const auto d = betteram::core::compile_theme(t, betteram::core::ColorScheme::Dark);
            const auto l = betteram::core::compile_theme(t, betteram::core::ColorScheme::Light);
            const bool pass = d.ok() && l.ok() &&
                              d.snapshot->all_contrast_checks_passed() &&
                              l.snapshot->all_contrast_checks_passed();
            std::cout << t.id << " (" << t.name << " v" << t.version << ") "
                      << "[E" << int(t.dials.energy) << "/R" << int(t.dials.rhythm) << "/M" << int(t.dials.motion) << "] "
                      << "glass=" << int(t.glass_surfaces) << " glow=" << int(t.glow_accents)
                      << " WCAG=" << (pass ? "PASS" : "FAIL") << "\n";
        }
        return 0;
    }

    if (cmd == "autoeq" && args.size() >= 2) {
        std::string query;
        for (std::size_t i = 1; i < args.size(); ++i) {
            if (!query.empty()) query += ' ';
            query += args[i];
        }
        const auto match = betteram::core::match_profile_for_device_name(query);
        if (!match) {
            std::cout << "No built-in AutoEQ curve matched \"" << query << "\" (using transparent pass).\n";
            return 0;
        }
        std::cout << "Matched AutoEQ : " << match->name << " (" << match->id << ")\n"
                  << "Preamp         : " << match->preamp_db << " dB\n"
                  << "BS2B Crossfeed : " << (match->crossfeed_enabled ? "ON" : "OFF") << "\n";
        return 0;
    }

    if (cmd == "init" && args.size() >= 3) {
        const auto kind = betteram::core::parse_package_kind(args[1]);
        if (!kind) {
            std::cerr << "Unknown package kind: " << args[1] << "\n";
            return 1;
        }
        const std::string& id = args[2];
        const std::filesystem::path target = (args.size() >= 4) ? std::filesystem::path(args[3]) / id : std::filesystem::path(id);
        std::error_code ec;
        std::filesystem::create_directories(target, ec);

        json manifest{
            {"schemaVersion", 1},
            {"id", id},
            {"name", id},
            {"kind", std::string(betteram::core::package_kind_name(*kind))},
            {"version", "0.1.0"},
            {"author", "local"},
            {"description", "BetterAM package starter."},
            {"dials", {{"energy", 2}, {"rhythm", 2}, {"motion", 1}}},
            {"dose", {{"glassSurfaces", 0}, {"glowAccents", 0}}},
        };
        std::ofstream ofs(target / "manifest.json", std::ios::binary);
        ofs << manifest.dump(2) << "\n";
        std::cout << "Scaffolded " << betteram::core::package_kind_name(*kind) << " at " << target.string() << "\n";
        return 0;
    }

    if (cmd == "verify" && args.size() >= 2) {
        const std::filesystem::path dir(args[1]);
        const std::filesystem::path mpath = dir / "manifest.json";
        if (!std::filesystem::exists(mpath)) {
            std::cerr << "FAIL: missing manifest.json in " << dir.string() << "\n";
            return 1;
        }
        const std::string raw = read_text(mpath);
        json doc;
        try {
            doc = json::parse(raw);
        } catch (const std::exception& ex) {
            std::cerr << "FAIL: manifest.json parse error: " << ex.what() << "\n";
            return 1;
        }

        if (!doc.contains("id") || !doc.contains("kind") || !doc.contains("version")) {
            std::cerr << "FAIL: manifest.json missing id, kind, or version\n";
            return 1;
        }
        if (!betteram::core::parse_package_kind(doc["kind"].get<std::string>())) {
            std::cerr << "FAIL: invalid package kind\n";
            return 1;
        }
        if (doc.contains("dose") && doc["dose"].is_object()) {
            const int glass = doc["dose"].value("glassSurfaces", 0);
            const int glow = doc["dose"].value("glowAccents", 0);
            if (glass > 2 || glow > 2) {
                std::cerr << "FAIL: Anti-Slop dose cap exceeded (glass=" << glass << ", glow=" << glow << ")\n";
                return 1;
            }
        }
        if (doc.contains("shader") && doc["shader"].is_string()) {
            const auto spath = dir / doc["shader"].get<std::string>();
            if (std::filesystem::exists(spath)) {
                const auto rep = betteram::core::validate_hlsl_sandbox(read_text(spath));
                if (!rep.allowed) {
                    std::cerr << "FAIL: HLSL sandbox rejected shader: " << rep.errors.front() << "\n";
                    return 1;
                }
            }
        }

        const auto digest = betteram::core::sha256(raw);
        std::cout << "PASS: " << doc["id"].get<std::string>() << " (" << doc["kind"].get<std::string>()
                  << " v" << doc["version"].get<std::string>() << ") manifest-sha256="
                  << betteram::core::to_hex_lower(digest) << "\n";
        return 0;
    }

    if (cmd == "journal") {
#ifdef _WIN32
        const auto db_path = betteram::win::betteram_data_root() / "betteram.db";
#else
        const auto db_path = std::filesystem::path(".betteram/betteram.db");
#endif
        betteram::core::StateStore store;
        if (!store.open(db_path.string())) {
            std::cerr << "Unable to open Listening Journal DB: " << db_path.string() << "\n";
            return 1;
        }
        const auto sum = store.listening_summary();
        std::cout << "Total plays     : " << sum.total_plays << "\n"
                  << "Completed plays : " << sum.completed_plays << "\n"
                  << "Total minutes   : " << (sum.total_played_ms / 60000) << "\n";
        return 0;
    }

    if (cmd == "rig" && args.size() >= 3 && args[1] == "export") {
        const betteram::core::ActiveSetupSnapshot snap{"atelier", "monitors-neutral", {}, {}};
        std::ofstream ofs(args[2], std::ios::binary);
        ofs << betteram::core::export_betteram_rig_json(snap) << "\n";
        std::cout << "Exported clean .betteram-rig to " << args[2] << "\n";
        return 0;
    }

    print_usage();
    return 1;
}
