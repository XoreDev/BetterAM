#include "betteram/core/crypto.hpp"
#include "test_framework.hpp"

#include <string_view>
#include <vector>

using namespace betteram::core;

BETTERAM_TEST(nist_sha256_and_sha512_vectors) {
    BETTERAM_CHECK_EQ(
        to_hex_lower(sha256("")),
        std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    BETTERAM_CHECK_EQ(
        to_hex_lower(sha256("abc")),
        std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    BETTERAM_CHECK_EQ(
        to_hex_lower(sha512("abc")),
        std::string(
            "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
            "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f"));
}

BETTERAM_TEST(rfc8032_ed25519_vector_1_empty_message) {
    Ed25519Seed seed{};
    BETTERAM_CHECK(from_hex(
        "9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60",
        seed));

    const Ed25519PublicKey pk = ed25519_public_key_from_seed(seed);
    BETTERAM_CHECK_EQ(
        to_hex_lower(pk),
        std::string("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a"));

    const std::vector<std::uint8_t> empty_msg;
    const Ed25519Signature sig = ed25519_sign(seed, empty_msg);
    BETTERAM_CHECK_EQ(
        to_hex_lower(sig),
        std::string(
            "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
            "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b"));
    BETTERAM_CHECK(ed25519_verify(pk, empty_msg, sig));
}

BETTERAM_TEST(rfc8032_ed25519_vector_2_one_byte_message) {
    Ed25519Seed seed{};
    BETTERAM_CHECK(from_hex(
        "4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb",
        seed));

    const Ed25519PublicKey pk = ed25519_public_key_from_seed(seed);
    BETTERAM_CHECK_EQ(
        to_hex_lower(pk),
        std::string("3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c"));

    const std::array<std::uint8_t, 1> msg = {0x72};
    const Ed25519Signature sig = ed25519_sign(seed, msg);
    BETTERAM_CHECK_EQ(
        to_hex_lower(sig),
        std::string(
            "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da"
            "085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00"));
    BETTERAM_CHECK(ed25519_verify(pk, msg, sig));
}

BETTERAM_TEST(rfc8032_ed25519_vector_3_two_byte_message) {
    Ed25519Seed seed{};
    BETTERAM_CHECK(from_hex(
        "c5aa8df43f9f837bedb7442f31dcb7b166d38535076f094b85ce3a2e0b4458f7",
        seed));

    const Ed25519PublicKey pk = ed25519_public_key_from_seed(seed);
    BETTERAM_CHECK_EQ(
        to_hex_lower(pk),
        std::string("fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025"));

    const std::array<std::uint8_t, 2> msg = {0xaf, 0x82};
    const Ed25519Signature sig = ed25519_sign(seed, msg);
    BETTERAM_CHECK_EQ(
        to_hex_lower(sig),
        std::string(
            "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac"
            "18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a"));
    BETTERAM_CHECK(ed25519_verify(pk, msg, sig));
}

BETTERAM_TEST(ed25519_rejects_tamper_malleable_s_and_revoked_keys) {
    Ed25519Seed seed{};
    for (std::size_t i = 0; i < seed.size(); ++i) seed[i] = static_cast<std::uint8_t>(i + 7);
    const Ed25519PublicKey pk = ed25519_public_key_from_seed(seed);

    const std::string text = "betteram-manifest-payload";
    const auto msg = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    Ed25519Signature sig = ed25519_sign(seed, msg);

    PinnedTrustStore store;
    store.add_key("root-2026-a", pk);
    BETTERAM_CHECK(store.verify("root-2026-a", msg, sig));

    // Flip 1 bit in signature -> must fail
    Ed25519Signature bad_sig = sig;
    bad_sig[10] ^= 0x01;
    BETTERAM_CHECK(!store.verify("root-2026-a", msg, bad_sig));

    // Force non-canonical S >= L -> must fail
    Ed25519Signature malleable = sig;
    malleable[63] = 0xff;
    BETTERAM_CHECK(!store.verify("root-2026-a", msg, malleable));

    // Revoke key -> must fail
    store.revoke_key("root-2026-a");
    BETTERAM_CHECK(!store.verify("root-2026-a", msg, sig));
}

int main() {
    return betteram::test::run_all("betteram_test_crypto");
}
