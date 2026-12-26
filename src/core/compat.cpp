#include "betteram/core/compat.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>

namespace betteram::core {

namespace {

using json = nlohmann::json;

[[nodiscard]] std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

[[nodiscard]] json serialize_payload(const CompatibilityManifest& m) {
    json builds = json::array();
    for (const auto& rule : m.supported_builds) {
        json exports_obj = json::object();
        // Sort DLL keys and symbol arrays for canonical signing determinism.
        std::vector<std::string> dlls;
        dlls.reserve(rule.required_exports.size());
        for (const auto& [dll, _] : rule.required_exports) {
            dlls.push_back(dll);
        }
        std::sort(dlls.begin(), dlls.end());

        for (const auto& dll : dlls) {
            auto syms = rule.required_exports.at(dll);
            std::sort(syms.begin(), syms.end());
            exports_obj[to_lower_ascii(dll)] = syms;
        }
        builds.push_back(json{
            {"version", rule.version.to_string()},
            {"requiredExports", exports_obj},
        });
    }

    return json{
        {"schemaVersion", m.schema_version},
        {"manifestSequence", m.manifest_sequence},
        {"minBetterAMVersion", m.min_betteram_version},
        {"keyId", m.key_id},
        {"supportedAppleMusic", builds},
    };
}

} // namespace

std::string PackageVersion::to_string() const {
    return std::to_string(major) + "." + std::to_string(minor) + "." +
           std::to_string(build) + "." + std::to_string(revision);
}

std::optional<PackageVersion> parse_package_version(std::string_view text) noexcept {
    if (text.empty()) return std::nullopt;
    std::array<std::uint32_t, 4> parts{0, 0, 0, 0};
    std::size_t part_idx = 0;
    std::size_t start = 0;

    while (start <= text.size() && part_idx < 4) {
        const std::size_t dot = text.find('.', start);
        const std::string_view seg = (dot == std::string_view::npos)
                                         ? text.substr(start)
                                         : text.substr(start, dot - start);
        if (seg.empty()) return std::nullopt;
        std::uint32_t value = 0;
        const auto [ptr, ec] = std::from_chars(seg.data(), seg.data() + seg.size(), value);
        if (ec != std::errc{} || ptr != seg.data() + seg.size()) {
            return std::nullopt;
        }
        parts[part_idx++] = value;
        if (dot == std::string_view::npos) break;
        start = dot + 1;
        if (start == text.size()) return std::nullopt; // trailing dot
    }

    if (part_idx != 4) return std::nullopt;
    // Reject extra dots beyond 4 components.
    if (std::count(text.begin(), text.end(), '.') != 3) return std::nullopt;

    return PackageVersion{parts[0], parts[1], parts[2], parts[3]};
}

ManifestVerification verify_compatibility_manifest(
    std::string_view manifest_json,
    const PinnedTrustStore& trust_store,
    std::uint64_t min_accepted_sequence) {
    json doc;
    try {
        doc = json::parse(manifest_json);
    } catch (const std::exception& ex) {
        return ManifestVerification{
            GateStatus::MalformedManifest,
            std::nullopt,
            std::string("JSON parse error: ") + ex.what(),
        };
    }

    if (!doc.is_object() || !doc.contains("payload") || !doc["payload"].is_object() ||
        !doc.contains("signatureHex") || !doc["signatureHex"].is_string()) {
        return ManifestVerification{
            GateStatus::MalformedManifest,
            std::nullopt,
            "Manifest must contain object 'payload' and string 'signatureHex'",
        };
    }

    const auto& payload = doc["payload"];
    if (!payload.contains("schemaVersion") || !payload["schemaVersion"].is_number_unsigned() ||
        !payload.contains("manifestSequence") || !payload["manifestSequence"].is_number_unsigned() ||
        !payload.contains("minBetterAMVersion") || !payload["minBetterAMVersion"].is_string() ||
        !payload.contains("keyId") || !payload["keyId"].is_string() ||
        !payload.contains("supportedAppleMusic") || !payload["supportedAppleMusic"].is_array()) {
        return ManifestVerification{
            GateStatus::MalformedManifest,
            std::nullopt,
            "Manifest payload missing required typed fields",
        };
    }

    const std::uint32_t schema_version = payload["schemaVersion"].get<std::uint32_t>();
    if (schema_version != 1) {
        return ManifestVerification{
            GateStatus::MalformedManifest,
            std::nullopt,
            "Unsupported compatibility manifest schemaVersion",
        };
    }

    const std::string key_id = payload["keyId"].get<std::string>();
    if (!trust_store.find(key_id).has_value()) {
        return ManifestVerification{
            GateStatus::UnknownKey,
            std::nullopt,
            "Unrecognized or revoked signing keyId: " + key_id,
        };
    }

    Ed25519Signature sig{};
    const std::string sig_hex = doc["signatureHex"].get<std::string>();
    if (!from_hex(sig_hex, sig)) {
        return ManifestVerification{
            GateStatus::InvalidSignature,
            std::nullopt,
            "signatureHex is not a valid 64-byte hex Ed25519 signature",
        };
    }

    // nlohmann::json::dump() serializes keys in deterministic lexicographical order.
    const std::string canonical_payload = payload.dump();
    const auto msg = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(canonical_payload.data()),
        canonical_payload.size());
    if (!trust_store.verify(key_id, msg, sig)) {
        return ManifestVerification{
            GateStatus::InvalidSignature,
            std::nullopt,
            "Ed25519 signature verification failed for payload",
        };
    }

    const std::uint64_t seq = payload["manifestSequence"].get<std::uint64_t>();
    if (seq < min_accepted_sequence) {
        return ManifestVerification{
            GateStatus::DowngradeRejected,
            std::nullopt,
            "Manifest sequence " + std::to_string(seq) +
                " is older than minimum accepted sequence " + std::to_string(min_accepted_sequence),
        };
    }

    CompatibilityManifest parsed{};
    parsed.schema_version = schema_version;
    parsed.manifest_sequence = seq;
    parsed.min_betteram_version = payload["minBetterAMVersion"].get<std::string>();
    parsed.key_id = key_id;

    for (const auto& item : payload["supportedAppleMusic"]) {
        if (!item.is_object() || !item.contains("version") || !item["version"].is_string() ||
            !item.contains("requiredExports") || !item["requiredExports"].is_object()) {
            return ManifestVerification{
                GateStatus::MalformedManifest,
                std::nullopt,
                "Invalid supportedAppleMusic entry",
            };
        }
        const auto ver = parse_package_version(item["version"].get<std::string>());
        if (!ver) {
            return ManifestVerification{
                GateStatus::MalformedManifest,
                std::nullopt,
                "Invalid 4-part Apple Music version in manifest",
            };
        }

        SupportedBuildRule rule{};
        rule.version = *ver;
        for (const auto& [dll_name, sym_arr] : item["requiredExports"].items()) {
            if (!sym_arr.is_array()) {
                return ManifestVerification{
                    GateStatus::MalformedManifest,
                    std::nullopt,
                    "requiredExports entry must be an array of symbol strings",
                };
            }
            std::vector<std::string> syms;
            for (const auto& s : sym_arr) {
                if (!s.is_string()) {
                    return ManifestVerification{
                        GateStatus::MalformedManifest,
                        std::nullopt,
                        "requiredExports symbol must be a string",
                    };
                }
                syms.push_back(s.get<std::string>());
            }
            rule.required_exports.emplace(to_lower_ascii(dll_name), std::move(syms));
        }
        parsed.supported_builds.push_back(std::move(rule));
    }

    return ManifestVerification{GateStatus::Allowed, std::move(parsed), "Verified"};
}

std::string sign_compatibility_manifest(
    const CompatibilityManifest& manifest,
    const Ed25519Seed& signing_seed) {
    const json payload = serialize_payload(manifest);
    const std::string canonical = payload.dump();
    const auto msg = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(canonical.data()),
        canonical.size());
    const Ed25519Signature sig = ed25519_sign(signing_seed, msg);

    json envelope{
        {"payload", payload},
        {"signatureHex", to_hex_lower(sig)},
    };
    return envelope.dump(2);
}

HostGateDecision evaluate_host_compatibility(
    const CompatibilityManifest& manifest,
    const ObservedHost& host) {
    const SupportedBuildRule* matched = nullptr;
    for (const auto& rule : manifest.supported_builds) {
        if (rule.version == host.apple_music_version) {
            matched = &rule;
            break;
        }
    }

    if (!matched) {
        return HostGateDecision{
            GateStatus::UntestedVersion,
            "Apple Music version " + host.apple_music_version.to_string() +
                " is not listed in the signed compatibility manifest; failing open.",
            {},
        };
    }

    std::vector<std::string> missing;
    for (const auto& [dll_key, required_syms] : matched->required_exports) {
        const auto dll_it = host.exports_by_dll.find(to_lower_ascii(dll_key));
        for (const auto& sym : required_syms) {
            if (dll_it == host.exports_by_dll.end() || !dll_it->second.contains(sym)) {
                missing.push_back(dll_key + "!" + sym);
            }
        }
    }

    if (!missing.empty()) {
        std::sort(missing.begin(), missing.end());
        return HostGateDecision{
            GateStatus::MissingExports,
            "Required Apple Music binary exports missing on version " +
                host.apple_music_version.to_string(),
            std::move(missing),
        };
    }

    return HostGateDecision{
        GateStatus::Allowed,
        "Host version and binary export invariants verified.",
        {},
    };
}

} // namespace betteram::core
