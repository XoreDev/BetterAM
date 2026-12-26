#include "betteram/core/exchange.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <unordered_set>

namespace betteram::core {

namespace {

using json = nlohmann::json;

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& ch : out) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return out;
}

bool looks_sensitive_key_or_value(std::string_view key, std::string_view value) {
    const std::string lk = to_lower_ascii(key);
    for (const char* kw : {"token", "secret", "password", "cookie", "apikey", "api_key", "auth", "bearer", "path", "dir"}) {
        if (lk.find(kw) != std::string::npos) return true;
    }
    // Scrub Windows/POSIX absolute filesystem paths from shareable recipes.
    if (value.size() >= 3 && std::isalpha(static_cast<unsigned char>(value[0])) && value[1] == ':' &&
        (value[2] == '\\' || value[2] == '/')) {
        return true;
    }
    if (value.starts_with("\\\\") || value.starts_with("/Users/") || value.starts_with("/home/")) {
        return true;
    }
    return false;
}

json serialize_catalog_payload(const ExchangeCatalog& cat) {
    json arr = json::array();
    for (const auto& e : cat.entries) {
        arr.push_back(json{
            {"id", e.id},
            {"name", e.name},
            {"kind", std::string(package_kind_name(e.kind))},
            {"version", e.version},
            {"author", e.author},
            {"description", e.description},
            {"archiveUrl", e.archive_url},
            {"sha256", e.sha256_hex},
            {"permissions", e.permissions},
            {"touchedZones", e.touched_zones},
            {"claimedShortcuts", e.claimed_shortcuts},
            {"tags", e.tags},
            {"wcagVerified", e.wcag_verified},
            {"zeroIdleGpuVerified", e.zero_idle_gpu_verified},
        });
    }
    return json{
        {"schemaVersion", cat.schema_version},
        {"catalogSequence", cat.catalog_sequence},
        {"keyId", cat.key_id},
        {"entries", arr},
    };
}

} // namespace

std::optional<PackageKind> parse_package_kind(std::string_view s) noexcept {
    if (s == "theme") return PackageKind::Theme;
    if (s == "extension") return PackageKind::Extension;
    if (s == "app") return PackageKind::App;
    if (s == "tweak") return PackageKind::Tweak;
    if (s == "dsp-preset") return PackageKind::DspPreset;
    if (s == "mix-profile") return PackageKind::MixProfile;
    if (s == "shader") return PackageKind::Shader;
    if (s == "lyrics-pack") return PackageKind::LyricsPack;
    if (s == "rig") return PackageKind::Rig;
    return std::nullopt;
}

std::string_view package_kind_name(PackageKind k) noexcept {
    switch (k) {
        case PackageKind::Theme: return "theme";
        case PackageKind::Extension: return "extension";
        case PackageKind::App: return "app";
        case PackageKind::Tweak: return "tweak";
        case PackageKind::DspPreset: return "dsp-preset";
        case PackageKind::MixProfile: return "mix-profile";
        case PackageKind::Shader: return "shader";
        case PackageKind::LyricsPack: return "lyrics-pack";
        case PackageKind::Rig: return "rig";
    }
    return "theme";
}

std::string sign_exchange_catalog(
    const ExchangeCatalog& catalog,
    const Ed25519Seed& signing_seed) {
    const json payload = serialize_catalog_payload(catalog);
    const std::string canonical = payload.dump();
    const auto msg = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(canonical.data()), canonical.size());
    const Ed25519Signature sig = ed25519_sign(signing_seed, msg);
    return json{{"payload", payload}, {"signatureHex", to_hex_lower(sig)}}.dump(2);
}

CatalogVerifyResult verify_exchange_catalog(
    std::string_view catalog_json,
    const PinnedTrustStore& trust_store,
    std::uint64_t min_sequence) {
    json doc;
    try {
        doc = json::parse(catalog_json);
    } catch (const std::exception& ex) {
        return {false, std::nullopt, std::string("Catalog JSON error: ") + ex.what()};
    }

    if (!doc.is_object() || !doc.contains("payload") || !doc["payload"].is_object() ||
        !doc.contains("signatureHex") || !doc["signatureHex"].is_string()) {
        return {false, std::nullopt, "Catalog missing payload or signatureHex"};
    }

    const auto& p = doc["payload"];
    if (!p.contains("schemaVersion") || !p["schemaVersion"].is_number_unsigned() ||
        !p.contains("catalogSequence") || !p["catalogSequence"].is_number_unsigned() ||
        !p.contains("keyId") || !p["keyId"].is_string() ||
        !p.contains("entries") || !p["entries"].is_array()) {
        return {false, std::nullopt, "Catalog payload missing required fields"};
    }

    const std::string key_id = p["keyId"].get<std::string>();
    Ed25519Signature sig{};
    if (!from_hex(doc["signatureHex"].get<std::string>(), sig)) {
        return {false, std::nullopt, "Malformed Ed25519 signatureHex"};
    }

    const std::string canonical = p.dump();
    const auto msg = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(canonical.data()), canonical.size());
    if (!trust_store.verify(key_id, msg, sig)) {
        return {false, std::nullopt, "Catalog Ed25519 signature verification failed"};
    }

    const std::uint64_t seq = p["catalogSequence"].get<std::uint64_t>();
    if (seq < min_sequence) {
        return {false, std::nullopt, "Catalog downgrade rejected"};
    }

    ExchangeCatalog cat{};
    cat.schema_version = p["schemaVersion"].get<std::uint32_t>();
    cat.catalog_sequence = seq;
    cat.key_id = key_id;

    for (const auto& item : p["entries"]) {
        if (!item.is_object() || !item.contains("id") || !item.contains("kind") || !item.contains("version")) {
            return {false, std::nullopt, "Malformed catalog entry"};
        }
        const auto kind = parse_package_kind(item["kind"].get<std::string>());
        if (!kind) {
            return {false, std::nullopt, "Unknown package kind"};
        }
        ExchangeEntry e{};
        e.id = item["id"].get<std::string>();
        e.name = item.value("name", e.id);
        e.kind = *kind;
        e.version = item["version"].get<std::string>();
        e.author = item.value("author", "");
        e.description = item.value("description", "");
        e.archive_url = item.value("archiveUrl", "");
        e.sha256_hex = item.value("sha256", "");
        if (item.contains("permissions") && item["permissions"].is_array()) {
            e.permissions = item["permissions"].get<std::vector<std::string>>();
        }
        if (item.contains("touchedZones") && item["touchedZones"].is_array()) {
            e.touched_zones = item["touchedZones"].get<std::vector<std::string>>();
        }
        if (item.contains("claimedShortcuts") && item["claimedShortcuts"].is_array()) {
            e.claimed_shortcuts = item["claimedShortcuts"].get<std::vector<std::string>>();
        }
        if (item.contains("tags") && item["tags"].is_array()) {
            e.tags = item["tags"].get<std::vector<std::string>>();
        }
        e.wcag_verified = item.value("wcagVerified", false);
        e.zero_idle_gpu_verified = item.value("zeroIdleGpuVerified", false);
        cat.entries.push_back(std::move(e));
    }

    return {true, std::move(cat), {}};
}

std::vector<std::string> diff_added_permissions(
    const std::vector<std::string>& existing_permissions,
    const std::vector<std::string>& next_permissions) {
    std::unordered_set<std::string> had(existing_permissions.begin(), existing_permissions.end());
    std::vector<std::string> added;
    for (const auto& perm : next_permissions) {
        if (!had.contains(perm)) added.push_back(perm);
    }
    std::sort(added.begin(), added.end());
    return added;
}

std::vector<PackageConflict> detect_package_conflicts(const std::vector<ExchangeEntry>& active_packages) {
    std::vector<PackageConflict> conflicts;
    std::unordered_map<std::string, std::string> zone_owner;
    std::unordered_map<std::string, std::string> shortcut_owner;

    for (const auto& pkg : active_packages) {
        for (const auto& z : pkg.touched_zones) {
            const auto it = zone_owner.find(z);
            if (it != zone_owner.end() && it->second != pkg.id) {
                conflicts.push_back(PackageConflict{it->second, pkg.id, "zone", z});
            } else {
                zone_owner[z] = pkg.id;
            }
        }
        for (const auto& sc : pkg.claimed_shortcuts) {
            const std::string norm = to_lower_ascii(sc);
            const auto it = shortcut_owner.find(norm);
            if (it != shortcut_owner.end() && it->second != pkg.id) {
                conflicts.push_back(PackageConflict{it->second, pkg.id, "shortcut", sc});
            } else {
                shortcut_owner[norm] = pkg.id;
            }
        }
    }
    return conflicts;
}

void RehearsalSession::start(
    const ActiveSetupSnapshot& baseline,
    const ActiveSetupSnapshot& candidate,
    double now_sec,
    double ttl_sec) {
    baseline_ = baseline;
    candidate_ = candidate;
    expires_at_sec_ = now_sec + std::max(1.0, ttl_sec);
    split_ratio_ = 0.5;
    active_ = true;
}

void RehearsalSession::set_split_curtain(double ratio) noexcept {
    split_ratio_ = std::clamp(ratio, 0.0, 1.0);
}

double RehearsalSession::remaining_seconds(double now_sec) const noexcept {
    if (!active_) return 0.0;
    return std::max(0.0, expires_at_sec_ - now_sec);
}

ActiveSetupSnapshot RehearsalSession::effective_setup(double now_sec) {
    if (!active_) return baseline_;
    if (now_sec >= expires_at_sec_) {
        active_ = false;
        return baseline_;
    }
    return candidate_;
}

ActiveSetupSnapshot RehearsalSession::revert() {
    active_ = false;
    return baseline_;
}

ActiveSetupSnapshot RehearsalSession::commit() {
    active_ = false;
    baseline_ = candidate_;
    return baseline_;
}

std::string export_betteram_rig_json(
    const ActiveSetupSnapshot& setup,
    const std::unordered_map<std::string, std::string>& raw_extra_settings) {
    json safe_overrides = json::object();
    for (const auto& [k, v] : setup.token_overrides) {
        if (!looks_sensitive_key_or_value(k, v)) {
            safe_overrides[k] = v;
        }
    }
    json safe_extra = json::object();
    for (const auto& [k, v] : raw_extra_settings) {
        if (!looks_sensitive_key_or_value(k, v)) {
            safe_extra[k] = v;
        }
    }

    json doc{
        {"format", "betteram-rig"},
        {"schemaVersion", 1},
        {"themeId", setup.theme_id},
        {"dspProfileId", setup.dsp_profile_id},
        {"enabledTweaks", setup.enabled_tweak_ids},
        {"tokenOverrides", safe_overrides},
        {"settings", safe_extra},
    };
    return doc.dump(2);
}

RigImportDiff preview_betteram_rig_import(
    std::string_view rig_json,
    const ActiveSetupSnapshot& current_setup) {
    RigImportDiff out{};
    json doc;
    try {
        doc = json::parse(rig_json);
    } catch (const std::exception& ex) {
        out.error = std::string("Invalid .betteram-rig JSON: ") + ex.what();
        return out;
    }

    const std::string fmt = doc.is_object() ? doc.value("format", "") : "";
    if (!doc.is_object() || (fmt != "betteram-rig" && fmt != "betteram-rig") || doc.value("schemaVersion", 0) != 1) {
        out.error = "Unsupported .betteram-rig format or schemaVersion";
        return out;
    }

    out.proposed.theme_id = doc.value("themeId", current_setup.theme_id);
    out.proposed.dsp_profile_id = doc.value("dspProfileId", current_setup.dsp_profile_id);
    if (doc.contains("enabledTweaks") && doc["enabledTweaks"].is_array()) {
        out.proposed.enabled_tweak_ids = doc["enabledTweaks"].get<std::vector<std::string>>();
    }
    if (doc.contains("tokenOverrides") && doc["tokenOverrides"].is_object()) {
        for (const auto& [k, v] : doc["tokenOverrides"].items()) {
            if (v.is_string() && !looks_sensitive_key_or_value(k, v.get<std::string>())) {
                out.proposed.token_overrides[k] = v.get<std::string>();
            }
        }
    }

    if (out.proposed.theme_id != current_setup.theme_id) {
        out.changes_summary.push_back("Theme: " + current_setup.theme_id + " -> " + out.proposed.theme_id);
    }
    if (out.proposed.dsp_profile_id != current_setup.dsp_profile_id) {
        out.changes_summary.push_back("DSP Profile: " + current_setup.dsp_profile_id + " -> " + out.proposed.dsp_profile_id);
    }
    if (out.proposed.enabled_tweak_ids != current_setup.enabled_tweak_ids) {
        out.changes_summary.push_back("Tweaks updated (" + std::to_string(out.proposed.enabled_tweak_ids.size()) + " enabled)");
    }

    out.valid = true;
    return out;
}

} // namespace betteram::core
