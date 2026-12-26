#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>

namespace betteram::core {

using Sha256Digest = std::array<std::uint8_t, 32>;
using Sha512Digest = std::array<std::uint8_t, 64>;
using Ed25519Seed = std::array<std::uint8_t, 32>;
using Ed25519PublicKey = std::array<std::uint8_t, 32>;
using Ed25519Signature = std::array<std::uint8_t, 64>;

// Constant-time byte comparison.
[[nodiscard]] bool constant_time_equal(
    std::span<const std::uint8_t> a,
    std::span<const std::uint8_t> b) noexcept;

// NIST FIPS 180-4 SHA-256 and SHA-512.
[[nodiscard]] Sha256Digest sha256(std::span<const std::uint8_t> data) noexcept;
[[nodiscard]] Sha256Digest sha256(std::string_view data) noexcept;

[[nodiscard]] Sha512Digest sha512(std::span<const std::uint8_t> data) noexcept;
[[nodiscard]] Sha512Digest sha512(std::string_view data) noexcept;

// RFC 8032 Ed25519 (pure Ed25519, canonical S < L and canonical y < p enforced).
[[nodiscard]] Ed25519PublicKey ed25519_public_key_from_seed(const Ed25519Seed& seed) noexcept;
[[nodiscard]] Ed25519Signature ed25519_sign(
    const Ed25519Seed& seed,
    std::span<const std::uint8_t> message) noexcept;
[[nodiscard]] bool ed25519_verify(
    const Ed25519PublicKey& public_key,
    std::span<const std::uint8_t> message,
    const Ed25519Signature& signature) noexcept;

// Hex encode / decode helpers.
[[nodiscard]] std::string to_hex_lower(std::span<const std::uint8_t> bytes);
[[nodiscard]] bool from_hex(std::string_view hex, std::span<std::uint8_t> out) noexcept;

// Pinned multi-key trust store supporting explicit key rotation without downtime.
class PinnedTrustStore {
public:
    void add_key(std::string key_id, Ed25519PublicKey pubkey);
    void revoke_key(std::string_view key_id);
    [[nodiscard]] std::optional<Ed25519PublicKey> find(std::string_view key_id) const;
    [[nodiscard]] bool verify(
        std::string_view key_id,
        std::span<const std::uint8_t> message,
        const Ed25519Signature& signature) const noexcept;

private:
    std::unordered_map<std::string, Ed25519PublicKey> keys_;
};

} // namespace betteram::core
